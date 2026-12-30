#include "apps/settings-shell/wallpaper/wallpaper_controller.h"
#include "apps/settings-shell/wallpaper/wallpaper_topics.h"

#include "apps/shell/account_session.h"
#include "core/wallpaper/favorites.h"
#include "core/wallpaper/playback_preferences.h"
#include "core/wallpaper/wallpaper_id_policy.h"
#include "platform/windows/local_settings_file_store.h"
#include "platform/windows/text_util.h"
#include "vendor/nlohmann/json.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <deque>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace lume::remake {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Action = ui::WallpaperAction;
constexpr std::size_t MaxPublicCounts = 64;
constexpr std::size_t MaxPublicCountsBytes = 16 * 1024;
constexpr std::int64_t PublicCountLifetimeSeconds = 24 * 60 * 60;
constexpr ULONGLONG LikeFreshMilliseconds = 120000;

std::int64_t UnixNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::wstring PlayerPath(HINSTANCE instance) {
    std::wstring path(32768, L'\0');
    const auto size = GetModuleFileNameW(instance, path.data(), static_cast<DWORD>(path.size()));
    if (!size || size >= path.size()) return {};
    path.resize(size);
    return (fs::path(path).parent_path() / L"wallpaper-runtime" / L"mpv.exe").wstring();
}

WallpaperDisplay ReadDisplay(const Json& record) {
    WallpaperDisplay display;
    const auto& id = record.at("id").get_ref<const std::string&>();
    const auto parsed = std::from_chars(id.data(), id.data() + id.size(), display.id);
    if (parsed.ec != std::errc{} || parsed.ptr != id.data() + id.size()) return {};
    display.name = text::Wide(record.at("name").get_ref<const std::string&>());
    display.width = record.value("width", 0);
    display.height = record.value("height", 0);
    display.primary = record.value("primary", false);
    display.wallpaperId = record.value("wallpaperId", std::string{});
    display.state = record.value("state", std::string{});
    display.error = record.value("error", std::string{});
    display.autoPaused = record.value("autoPaused", false);
    return display;
}
} // namespace

std::optional<fs::path> LegacyWallpaperPaths::Preferred(const fs::path& settings) noexcept {
    try {
        if (!settings.is_absolute()) return fs::path{};
        for (const auto* name : {L"application-settings.json", L"application-settings.json.bak"}) {
            const auto config = settings / name;
            if (!fs::exists(config)) continue;
            std::string bytes;
            if (!platform::windows::LocalSettingsFileStore{}.ReadBounded(config.u8string(), 65536, bytes))
                return std::nullopt;
            const auto decoded = application_settings::DecodePreferences(bytes);
            if (!decoded.error.empty()) continue;
            // A valid reset to the default must supersede an older choice.
            const auto chosen = fs::u8path(decoded.preferences.wallpaperDirectory);
            return chosen.is_absolute() ? chosen : fs::path{};
        }
        return fs::path{};
    } catch (...) { return std::nullopt; }
}

std::optional<std::string> LegacyWallpaperPaths::Find(const fs::path& current) const noexcept {
    try {
        if (settingsUnavailable) return std::nullopt;
        // GetWallpaperRootPathFor also creates, moves and tests writes to the
        // old folders. Only look for existing manifests, in original shell order.
        const auto preferred = Preferred(settings);
        if (!preferred) return std::nullopt;
        const auto& chosen = *preferred;
        // Don't silently switch to an older installation-side library if the
        // configured drive is offline. Reconnecting it should restore the rows.
        if (chosen.is_absolute() && !fs::is_directory(chosen)) return std::nullopt;
        const auto installed = program / L"Wallpapers", historical = localData / L"Wallpapers";
        for (const auto& folder : {chosen, previousProgram / L"Wallpapers", installed, historical}) {
            if (!folder.is_absolute()) continue;
            if (!fs::exists(folder / L"library.json") && !fs::exists(folder / L"library.json.bak")) continue;
            // First-run discovery can precede creation of the new library.
            // equivalent() requires two existing endpoints on Windows.
            if (fs::exists(current) && fs::equivalent(folder, current)) return std::string{};
            return folder.u8string();
        }
        return std::string{};
    } catch (...) { return std::nullopt; }
}

struct WallpaperController::Impl {
    HINSTANCE instance = nullptr;
    HWND owner = nullptr;
    fs::path root;
    LegacyWallpaperPaths legacy;
    Account account;
    shell::WallpaperSessionOptions::NativeCatalogFixture fixture;
    std::function<wallpaper::CatalogResult(const std::atomic<bool>&)> featuredFixture;
    std::function<void()> changed;
    std::function<bool()> quotaHandler;
    bool paidMember = false;
    // Serialize policy updates from the settings worker with UI-thread
    // creation and destruction. Session callbacks never take this lock.
    std::mutex policyMutex;
    PerformanceSettings performance;
    platform::windows::LocalSettingsFileStore files;
    wallpaper::LoadedFavorites favorites;
    wallpaper::LoadedFavorites memberLikes;
    std::unique_ptr<shell::WallpaperSession> session;
    WallpaperState state;
    std::uint64_t itemsVersion = 0;
    bool requestedImages = false, requestedVideos = false;
    ULONGLONG requestedFeaturedAt=0;
    bool galleryOpen = false, panelOpen = false, choosing = false;
    bool playlistRead = false, playlistStopped = false;
    std::uint64_t playbackRevision = 0;
    bool dismissedDownloadError = false, showingDownloadError = false;

    // AccountSession has one selected wallpaper. Each visible card borrows it
    // for a single read; explicit clicks take priority over background reads.
    struct LikeEntry {
        WallpaperLikes value;
        ULONGLONG expires = 0;
    };
    struct LikeIntent {
        std::string id;
        bool liked;
    };
    enum class LikePhase { Reading, Ready, Writing };
    struct Engagement {
        std::unordered_map<std::string, LikeEntry> cache;
        std::vector<std::string> visible;
        std::deque<LikeIntent> clicks;
        std::string selected;
        LikePhase phase = LikePhase::Reading;
        ULONGLONG refreshAt = MAXULONGLONG;
        bool posted = false;
    } likes;
    std::string likeAccount;
    struct PublicCount {
        std::uint64_t count = 0;
        std::int64_t savedAt = 0;
    };
    std::unordered_map<std::string, PublicCount> publicCounts;
    bool publicCountsDirty = false, publicCountsLoaded = false;

    void Notify() const {
        if (changed) changed();
    }

    void ScheduleLikes() {
        if (likes.posted) return;
        likes.posted = true;
        Notify();
    }

    bool Official(const std::string& id) const {
        return wallpaper::IsSafeWallpaperId(id) && std::any_of(state.items.begin(), state.items.end(),
            [&](const auto& item) { return item.official && item.id == id; });
    }

    const LikeIntent* PendingLike(const std::string& id) const {
        const auto it = std::find_if(likes.clicks.begin(), likes.clicks.end(),
            [&](const auto& intent) { return intent.id == id; });
        return it == likes.clicks.end() ? nullptr : &*it;
    }

    WallpaperLikes ConfirmedLikes(const std::string& id) const {
        const auto it = likes.cache.find(id);
        if (it != likes.cache.end() && it->second.expires > GetTickCount64() && it->second.value.count)
            return it->second.value;
        WallpaperLikes value;
        value.liked = std::find(memberLikes.ids.begin(), memberLikes.ids.end(), id) != memberLikes.ids.end();
        return value;
    }

    void EndSelection() {
        if (likes.selected.empty() || likes.phase == LikePhase::Writing) return;
        likes.selected.clear();
        if (auto* service = account ? account() : nullptr)
            service->HandleWallpaper({Action::EndStats});
    }

    bool ShowingLikeError() const {
        return state.error == "WALLPAPER_AUTH_REQUIRED" || state.error == "WALLPAPER_LIKE_FAILED";
    }
    void ClearLikeError() { if (ShowingLikeError()) state.error.clear(); }

    void TrimLikes() {
        // Never evict a visible card and start a refetch cycle. Overflow is
        // only possible if the viewport itself contains more than 128 cards.
        while (likes.cache.size() > 128) {
            auto oldest = likes.cache.end();
            for (auto it = likes.cache.begin(); it != likes.cache.end(); ++it) {
                if (std::find(likes.visible.begin(), likes.visible.end(), it->first) != likes.visible.end() ||
                    PendingLike(it->first)) continue;
                if (oldest == likes.cache.end() || it->second.expires < oldest->second.expires) oldest = it;
            }
            if (oldest == likes.cache.end()) break;
            likes.cache.erase(oldest);
        }
    }

    bool Fail(const char* code) {
        state.error = code;
        Notify();
        return false;
    }

    std::string FavoritesPath() const { return (root / "favorites.json").u8string(); }
    std::string LikesPath() const {
        // Account IDs are opaque, never path components.
        constexpr char hex[]="0123456789abcdef";
        std::string key;
        for (const unsigned char ch : likeAccount) {
            key += hex[ch >> 4];
            key += hex[ch & 15];
        }
        return (root / ("likes-" + key + ".json")).u8string();
    }
    std::vector<std::string> SavedItems() const {
        auto ids=favorites.ids;
        ids.insert(ids.end(),memberLikes.ids.begin(),memberLikes.ids.end());
        return ids;
    }
    void LoadLikes() {
        memberLikes = likeAccount.empty() ? wallpaper::LoadedFavorites{} :
            wallpaper::FavoritesStore(files).Load(LikesPath());
    }
    // Public totals can paint immediately on restart or identity change, but
    // never satisfy the live stats queue or supply the user's own heart.
    std::string PublicCountsPath() const { return (root / "like-counts.json").u8string(); }
    void LoadPublicCounts() {
        if (publicCountsLoaded) return;
        publicCountsLoaded = true;
        try {
            std::string text;
            if (!files.ReadBounded(PublicCountsPath(), MaxPublicCountsBytes, text)) return;
            const auto json = account::StrictJson(text, MaxPublicCountsBytes);
            if (!json.is_object() || json.size() != 2 || json.value("version", 0) != 1 ||
                !json.contains("counts") || !json.at("counts").is_array() ||
                json.at("counts").size() > MaxPublicCounts) return;
            const auto now = UnixNow();
            for (const auto& row : json.at("counts")) {
                if (!row.is_object() || row.size() != 3 || !row.contains("id") || !row.at("id").is_string() ||
                    !row.contains("count") || !row.at("count").is_number_unsigned() ||
                    !row.contains("savedAt") || !row.at("savedAt").is_number_integer()) continue;
                const auto id = row.at("id").get<std::string>();
                const auto savedAt = row.at("savedAt").get<std::int64_t>();
                if (!wallpaper::IsSafeWallpaperId(id) || row.at("count") > 9007199254740991ull ||
                    savedAt <= 0 || savedAt > now ||
                    now - savedAt > PublicCountLifetimeSeconds) continue;
                publicCounts.insert_or_assign(id, PublicCount{row.at("count").get<std::uint64_t>(), savedAt});
            }
        } catch (...) {
            publicCounts.clear();
        }
    }
    void PersistPublicCounts() noexcept {
        if (!publicCountsDirty || root.empty()) return;
        // One bounded write after a visible read batch or when leaving the
        // gallery, never in Paint or once per result.
        publicCountsDirty = false;
        try {
            const auto now = UnixNow();
            Json rows = Json::array();
            for (const auto& [id, value] : publicCounts) {
                if (now < value.savedAt || now - value.savedAt > PublicCountLifetimeSeconds) continue;
                rows.push_back({{"id", id}, {"count", value.count}, {"savedAt", value.savedAt}});
            }
            const auto text = Json{{"version", 1}, {"counts", std::move(rows)}}.dump();
            if (text.size() > MaxPublicCountsBytes) return;
            const auto path = PublicCountsPath(), temporary = path + ".tmp";
            if (!files.Write(temporary, text) || !files.Rename(temporary, path)) files.Remove(temporary);
        } catch (...) { /* An optional hint must not interrupt closing. */ }
    }
    std::optional<std::uint64_t> PublicCountValue(const std::string& id) const {
        const auto it = publicCounts.find(id);
        if (it == publicCounts.end()) return {};
        const auto now = UnixNow();
        if (it->second.savedAt > now || now - it->second.savedAt > PublicCountLifetimeSeconds) return {};
        return it->second.count;
    }
    void RememberPublicCount(const std::string& id, std::uint64_t count) {
        if (publicCounts.size() >= MaxPublicCounts && !publicCounts.count(id)) {
            const auto oldest = std::min_element(publicCounts.begin(), publicCounts.end(),
                [](const auto& a, const auto& b) { return a.second.savedAt < b.second.savedAt; });
            publicCounts.erase(oldest);
        }
        publicCounts.insert_or_assign(id, PublicCount{count, UnixNow()});
        publicCountsDirty = true;
    }
    void RememberLike(const std::string& id,bool liked) {
        if (likeAccount.empty() || !memberLikes.writable) return;
        auto ids=memberLikes.ids;
        auto it=std::find(ids.begin(),ids.end(),id);
        if ((it!=ids.end())==liked) return;
        if (liked) ids.push_back(id); else ids.erase(it);
        if (!wallpaper::FavoritesStore(files).Save(LikesPath(),ids)) {
            state.error="WALLPAPER_FAVORITES_SAVE";
            return;
        }
        memberLikes.ids=std::move(ids);
        if (session && Visible()) session->SetNativeFavorites(SavedItems());
        state.itemsVersion=++itemsVersion;
    }

    bool Visible() const { return galleryOpen || panelOpen || playlistRead; }

    bool RequestCatalog(bool images, bool force) {
        if (!Visible() || !session) return false;
        auto& requested = images ? requestedImages : requestedVideos;
        if (requested && !force) return true;
        requested = true;
        session->EnsureNativeCatalog(images, force);
        return true;
    }

    void Receive(const std::wstring& message) {
        if (!Visible()) {
            if (session && !session->HasWork()) Notify();
            return;
        }
        try {
            const auto update = Json::parse(text::Utf8(message));
            const bool wasShowingFailure = showingDownloadError;
            if (update.at("type") == "wallpaper-state") {
                showingDownloadError = false;
                // Catalog updates are independent of the account's like result.
                // A late success snapshot must not erase a rejected click.
                auto error = update.value("error", std::string{});
                if (!error.empty() || !ShowingLikeError()) state.error = std::move(error);
                state.status = update.value("catalogStatus", std::string{});
                state.catalogError = update.value("catalogError", std::string{});
                const auto detail = state.catalogError.find(':');
                if (detail != std::string::npos) state.catalogError.resize(detail);
                if (state.catalogError == "WALLPAPER_CATALOG_CACHED") state.catalogError.clear();
                state.loading = state.status == "loading";
                state.hasImages = update.value("hasImages", false);
                state.hasVideos = update.value("hasVideos", false);
                state.moreImages = update.value("moreImages", false);
                state.moreVideos = update.value("moreVideos", false);
                state.selectedTopic = update.value("selectedTopic", 0u);
                state.indexedTopic = update.value("indexedTopic", 0u);
                state.hasFeatured=update.value("hasFeatured",false);
                state.featuredLoading=update.value("featuredLoading",false);
                state.featuredError=update.value("featuredError",std::string{});
                state.panelIndexed = panelOpen && update.value("panelIndexed", false);
                state.panelMore = state.panelIndexed && update.value("panelMore", false);
                state.panelTab = panelOpen ? update.value("panelTab", 0u) : 0u;
                state.panelSeed = panelOpen ? update.value("panelSeed", 0u) : 0u;
                state.busy = update.at("status") == "busy";
                state.playerAvailable = update.value("playerAvailable", false);
                state.queued = update.at("downloadQueue").get<std::vector<std::string>>();
                state.displays.clear();
                for (const auto& record : update.at("displays")) {
                    auto display = ReadDisplay(record);
                    if (display.id) state.displays.push_back(std::move(display));
                }
                if (state.error.empty() && update.at("loadStatus") == "failed")
                    state.error = "WALLPAPER_SAVE_FAILED";
                if (state.error.empty() && !favorites.writable) state.error = "WALLPAPER_FAVORITES_LOAD";
            }
            const auto& download = update.at("download");
            const bool wasDownloading = !state.downloading.empty();
            state.downloading = download.at("status") == "running" ?
                download.at("id").get<std::string>() : std::string{};
            state.downloadThumbnail = state.downloading.empty() ? std::string{} :
                download.value("thumbnail",std::string{});
            state.received = download.value("received", std::uint64_t{});
            state.total = download.value("total", std::uint64_t{});
            // Keep a failed transfer visible through any follow-up snapshots
            // until the user's next action or another transfer starts.
            if (download.at("status") != "failed") {
                dismissedDownloadError = state.quotaHandled = false;
            } else {
                const auto& failure = download.at("error").get_ref<const std::string&>();
                if (failure == "WALLPAPER_DOWNLOAD_QUOTA") {
                    // Authorization always publishes a running transfer first.
                    // Later catalog snapshots replay the failure, not a new event.
                    if (wasDownloading && (galleryOpen || panelOpen)) {
                        state.quotaHandled = quotaHandler && quotaHandler();
                        dismissedDownloadError = state.quotaHandled;
                    } else if (!wasShowingFailure) dismissedDownloadError = true;
                    // A rejected transfer with queued items also sets the session error.
                    if (state.error == failure) state.error.clear();
                }
                if (!dismissedDownloadError && state.error.empty()) {
                    state.error = paidMember && failure == "WALLPAPER_DOWNLOAD_QUOTA" ?
                        "WALLPAPER_VIP_QUOTA" : failure;
                    showingDownloadError = true;
                }
            }
        } catch (...) {
            state.loading = false;
            state.error = "WALLPAPER_RUNTIME_FAILED";
        }
        Notify();
    }

    bool Start() {
        if (session) return true;
        if (root.empty()) return false;
        std::lock_guard lock(policyMutex);
        try {
            shell::WallpaperSessionOptions options;
            options.root = root.u8string();
            options.frameRoot = legacy.frameRoot;
            if (legacy.settingsUnavailable || !legacy.settings.empty() || !legacy.program.empty() || !legacy.localData.empty())
                options.findLegacyLibrary = [paths = legacy, current = root] { return paths.Find(current); };
            options.executable = PlayerPath(instance);
            options.performanceSettings = performance;
            options.verification = static_cast<bool>(fixture);
            options.verificationNativeCatalog = fixture;
            options.verificationFeaturedCatalog = featuredFixture;
            options.nativeTopicIndex = ReadIndexedTopic;
            options.nativePanelIndex = ReadPanelIndex;
            options.nativeItems = [this](std::vector<WallpaperItem> items) {
                if (!Visible()) return;
                for (auto& item : items) {
                    if (!item.official) continue;
                    const auto* reviewed = FindReviewedWallpaper(item.id);
                    if (reviewed && reviewed->title) item.title = reviewed->title;
                }
                if (!favorites.ids.empty()) {
                    std::unordered_set<std::string_view> marked(favorites.ids.begin(), favorites.ids.end());
                    for (auto& item : items) item.favorite = marked.count(item.id) != 0;
                }
                state.items = std::move(items);
                state.itemsVersion = ++itemsVersion;
            };
            options.authorizeDownload = [this](std::string id, std::string source,
                                                shell::WallpaperSessionOptions::AdmissionResult completed) {
                try {
                    if (auto* service = account ? account() : nullptr) {
                        if (service->SignedIn()) {
                            service->AuthorizeWallpaperDelivery(std::move(id), std::move(source), completed);
                            return;
                        }
                    }
                    // Allow direct download of self-hosted FakeM static wallpapers from sumiger.me without OIDC login.
                    if (source.rfind("https://sumiger.me/fakem/", 0) == 0 ||
                        source.rfind("https://static.sumiger.me/fakem/", 0) == 0) {
                        completed({}, {});
                        return;
                    }
                } catch (...) {}
                completed("WALLPAPER_DOWNLOAD_AUTHORIZATION", {});
            };
            session = std::make_unique<shell::WallpaperSession>(instance, std::move(options),
                [this](const std::wstring& update) { Receive(update); });
            if (session->Restore()) return true;
        } catch (...) {}
        session.reset();
        return false;
    }

    bool Acquire(bool& client, bool loading) {
        if (client) return true;
        if (!Start()) return Fail("WALLPAPER_RUNTIME_FAILED");
        const bool first = !galleryOpen && !panelOpen;
        client = true;
        if (first) {
            state.loading = loading;
            LoadPublicCounts();
            favorites = wallpaper::FavoritesStore(files).Load(FavoritesPath());
            LoadLikes();
            session->SetNativePageVisible(true, SavedItems());
        } else if (!state.hasImages && !state.loading) {
            // A failed static request by the other view must not permanently
            // suppress a retry when this view is opened. Never retry in Paint.
            requestedImages = false;
        }
        return true;
    }

    void ReleaseProjectionIfUnused() {
        if (Visible()) return;
        session->SetNativePageVisible(false);
        state = {};
        requestedImages = requestedVideos = false;
        requestedFeaturedAt=0;
        favorites = {};
        if (likes.phase != LikePhase::Writing) memberLikes = {};
        dismissedDownloadError = showingDownloadError = false;
        Notify();
    }

    bool Send(Action action, const std::string& id = {}, std::uint64_t display = 0) {
        const bool panelCommand = action == Action::Download || action == Action::CancelDownload ||
            (display && (action == Action::Apply || action == Action::Stop));
        if ((!galleryOpen && !(panelOpen && panelCommand)) || !session || choosing) return false;
        ui::WallpaperPageCommand command;
        command.action = action;
        command.id = id;
        command.display = display;
        ClearLikeError();
        if (state.downloading.empty()) dismissedDownloadError = true;
        // The native file picker runs a nested message loop.
        choosing = action == Action::Import;
        const bool submitted = session->HandlePage(command, owner);
        if (submitted) {
            if (action == Action::Apply || action == Action::ApplyAll) {
                ++playbackRevision;
                playlistStopped = false;
            } else if (action == Action::Stop || action == Action::StopAll) {
                ++playbackRevision;
                playlistStopped = !display || std::none_of(state.displays.begin(), state.displays.end(),
                    [display](const auto& other) { return other.id != display && !other.wallpaperId.empty(); });
            } else if (action == Action::Pause || action == Action::Resume || action == Action::Remove) {
                ++playbackRevision;
            }
        }
        choosing = false;
        if (root.empty()) {
            std::lock_guard lock(policyMutex);
            session.reset();
        }
        if (!Visible()) Notify();
        return submitted;
    }
};

WallpaperController::WallpaperController(shell::WallpaperSessionOptions::NativeCatalogFixture fixture,
    std::function<wallpaper::CatalogResult(const std::atomic<bool>&)> featuredFixture)
    : impl_(std::make_unique<Impl>()) {
    impl_->fixture=std::move(fixture);impl_->featuredFixture=std::move(featuredFixture);
}
WallpaperController::~WallpaperController() { Shutdown(); }

bool WallpaperController::Initialize(HINSTANCE instance, HWND owner, std::string root, Account account,
        std::function<void()> changed, PerformanceSettings performance, LegacyWallpaperPaths legacy) {
    Shutdown();
    auto& self = *impl_;
    if (self.choosing) return false;
    try {
        const auto directory = fs::u8path(root);
        if (!directory.is_absolute() || root.find('\0') != std::string::npos) return false;
        if (legacy.frameRoot.empty()) legacy.frameRoot = directory / L"frames";
        if (!legacy.frameRoot.is_absolute() || legacy.frameRoot.native().find(L'\0') != std::wstring::npos)
            return false;
        self.instance = instance;
        self.owner = owner;
        self.root = directory;
        self.legacy = std::move(legacy);
        self.account = std::move(account);
        self.changed = std::move(changed);
        {
            std::lock_guard lock(self.policyMutex);
            self.performance = std::move(performance);
        }
        // An unused page must not create a worker, media folder, or network
        // request. Only saved playback or unfinished desktop restoration needs it.
        const auto saved = wallpaper::PlaybackPreferencesStore(self.files).Load(
            (directory / "preferences.json").u8string());
        if (!saved.value.displays.empty()) return self.Start();
        std::error_code ec;
        if (saved.status == "loaded" && fs::file_size(self.legacy.frameRoot / L"frames.json", ec) > 2 && !ec)
            return self.Start();
        return true;
    } catch (...) { return false; }
}

bool WallpaperController::BeginPlaylistRead() {
    auto& self = *impl_;
    if (self.choosing || self.playlistRead || !self.Start()) return false;
    // No catalog or like/favorite lookups for a background tick. Release the
    // transient library vector as soon as the actor has accepted the change.
    if (!self.Visible()) self.session->SetNativePageVisible(true);
    self.playlistRead = true;
    return true;
}

void WallpaperController::EndPlaylistRead() {
    if (!impl_->playlistRead) return;
    impl_->playlistRead = false;
    impl_->ReleaseProjectionIfUnused();
}

bool WallpaperController::ApplyForPlaylist(const std::string& id, std::uint64_t display, int durationMs) {
    return impl_->playlistRead && impl_->session && !impl_->choosing &&
        impl_->session->ApplyForPlaylist(id, display, durationMs);
}

std::uint64_t WallpaperController::PlaybackRevision() const { return impl_->playbackRevision; }
bool WallpaperController::PlaylistStopped() const { return impl_->playlistStopped; }
void WallpaperController::ResumePlaylist() { impl_->playlistStopped = false; }

bool WallpaperController::Open(bool mine, bool needImages) {
    auto& self = *impl_;
    if (!self.Acquire(self.galleryOpen, !mine)) return false;
    return mine || EnsureCatalog(needImages);
}

void WallpaperController::Close() {
    auto& self = *impl_;
    if (!self.galleryOpen) return;
    self.galleryOpen = false;
    if (self.likes.phase == Impl::LikePhase::Writing) {
        // A dispatched POST can still take effect. Keep its response and the
        // matching account's saved list until confirmation, not pending taps.
        while (self.likes.clicks.size() > 1) self.likes.clicks.pop_back();
    } else {
        self.EndSelection();
        self.likes.clicks.clear();
        self.likes.phase = Impl::LikePhase::Reading;
        self.PersistPublicCounts();
    }
    self.likes.visible.clear();
    self.likes.refreshAt = MAXULONGLONG;
    self.likes.posted = false;
    self.TrimLikes();
    self.ReleaseProjectionIfUnused();
}

bool WallpaperController::OpenPanel(unsigned tab, unsigned seed, std::size_t count) {
    auto& self = *impl_;
    if (tab > 2 || !self.Acquire(self.panelOpen, tab!=2)) return false;
    // The actor processes commands in order. Let the first cache projection
    // include the requested ranks instead of rebuilding every item twice.
    if (count) SetPanelFeed(tab, seed, count);
    return tab==0?EnsureFeatured():tab==2?true:EnsureCatalog(true);
}

void WallpaperController::SetPanelFeed(unsigned tab, unsigned seed, std::size_t count) {
    if (impl_->panelOpen && impl_->session) {
        impl_->session->SetNativePanelFeed(tab,seed,count);
        if(tab==0)EnsureFeatured();
        else if(tab==1)EnsureCatalog(true);
    }
}

void WallpaperController::ClosePanel() {
    auto& self = *impl_;
    if (!self.panelOpen) return;
    self.panelOpen = false;
    if (self.galleryOpen || self.playlistRead) self.session->SetNativePanelFeed(0, 0, 0);
    self.ReleaseProjectionIfUnused();
}

void WallpaperController::ReleaseIdle() {
    if (!impl_->galleryOpen) impl_->EndSelection();
    if (impl_->Visible() || !impl_->session) return;
    std::lock_guard lock(impl_->policyMutex);
    if (!HasWork()) impl_->session.reset();
}

bool WallpaperController::SetPerformanceSettings(const PerformanceSettings& settings) {
    if (!application_settings::IsValidPerformanceSettings(settings)) return false;
    std::lock_guard lock(impl_->policyMutex);
    if (impl_->session && !impl_->session->SetPerformanceSettings(settings)) return false;
    impl_->performance = settings;
    return true;
}

void WallpaperController::Shutdown() {
    impl_->changed = {};
    impl_->quotaHandler = {};
    EndPlaylistRead();
    impl_->playlistStopped = false;
    ClosePanel();
    Close();
    impl_->PersistPublicCounts();
    impl_->publicCounts.clear();
    impl_->publicCountsLoaded = false;
    impl_->memberLikes = {};
    std::lock_guard lock(impl_->policyMutex);
    // Tray exit can run during the file picker's nested message loop.
    // Stop now, but let HandlePage return before destroying its receiver.
    if (impl_->choosing) impl_->session->Shutdown();
    else impl_->session.reset();
    impl_->account = {};
    impl_->likes = {};
    impl_->likeAccount.clear();
    impl_->paidMember = false;
    impl_->root.clear();
}

bool WallpaperController::HasWork() const {
    return impl_->choosing || (impl_->session && impl_->session->HasWork());
}

const WallpaperState& WallpaperController::State() const { return impl_->state; }
bool WallpaperController::EnsureCatalog(bool needImages) { return impl_->RequestCatalog(needImages, false); }
bool WallpaperController::Refresh(bool needImages) { return impl_->RequestCatalog(needImages, true); }
bool WallpaperController::EnsureFeatured(bool force) {
    if(!impl_->Visible()||!impl_->session)return false;
    const auto now=GetTickCount64();
    if(!force&&impl_->requestedFeaturedAt&&now-impl_->requestedFeaturedAt<300000)return true;
    impl_->requestedFeaturedAt=now;
    impl_->session->EnsureNativeFeatured(force);return true;
}
void WallpaperController::SelectTopic(unsigned topic) {
    if (impl_->galleryOpen && impl_->session) impl_->session->SetNativeTopic(topic);
}
bool WallpaperController::LoadMore(bool images) {
    auto& self = *impl_;
    if (!self.Visible() || !self.session || self.state.loading ||
        !(images ? self.state.moreImages : self.state.moreVideos)) return false;
    self.state.loading = true;
    self.session->LoadMoreNativeCatalog(images);
    return true;
}
bool WallpaperController::Import() { return impl_->Send(Action::Import); }

bool WallpaperController::Import(std::vector<std::wstring> paths) {
    if (!impl_->galleryOpen || !impl_->session || impl_->choosing || paths.empty()) return false;
    if (impl_->state.downloading.empty()) impl_->dismissedDownloadError = true;
    impl_->session->HandleDroppedFiles(std::move(paths));
    return true;
}

bool WallpaperController::PreviewVideo(const std::string& id,
        std::function<void(std::wstring,shell::WallpaperSession::PreviewStream)> play) {
    return impl_->galleryOpen && impl_->session && impl_->session->PreviewVideo(id,std::move(play));
}

bool WallpaperController::ToggleFavorite(const std::string& id) {
    auto& self = *impl_;
    if (!self.galleryOpen || !self.session) return false;
    const auto selected = std::find_if(self.state.items.begin(), self.state.items.end(),
        [&](const auto& item) { return item.id == id; });
    if (selected == self.state.items.end()) return self.Fail("WALLPAPER_LIBRARY_NOT_FOUND");
    if (!self.favorites.writable) return self.Fail("WALLPAPER_FAVORITES_LOAD");
    auto ids = self.favorites.ids;
    const auto found = std::find(ids.begin(), ids.end(), id);
    if (found == ids.end()) ids.push_back(id);
    else ids.erase(found);
    if (!wallpaper::FavoritesStore(self.files).Save(self.FavoritesPath(), ids))
        return self.Fail("WALLPAPER_FAVORITES_SAVE");
    self.favorites.ids = std::move(ids);
    self.session->SetNativeFavorites(self.SavedItems());
    selected->favorite = !selected->favorite;
    self.state.itemsVersion = ++self.itemsVersion;
    if (self.state.downloading.empty()) self.dismissedDownloadError = true;
    self.state.error.clear();
    self.Notify();
    return true;
}

WallpaperLikes WallpaperController::Likes(const std::string& id) const {
    auto value = impl_->ConfirmedLikes(id);
    // Never persist a prediction. The grid and the detail view use the same
    // pending intent; dropping it on an error restores the confirmed values.
    if (const auto* click = impl_->PendingLike(id)) {
        value.busy = true;
        if (value.count && value.liked != click->liked) {
            if (click->liked) ++*value.count;
            else if (*value.count) --*value.count;
        }
        value.liked = click->liked;
    }
    // An old public count may already include this user's like. Do not
    // increment it speculatively without a current same-account snapshot.
    if (!value.count) value.count = impl_->PublicCountValue(id);
    return value;
}

bool WallpaperController::ConfirmedLike(const std::string& id) const {
    return impl_->ConfirmedLikes(id).liked;
}

void WallpaperController::SetVisibleLikes(const std::vector<std::string>& ids) {
    auto& self = *impl_;
    if (!self.galleryOpen) return;
    auto& likes = self.likes;
    if (likes.visible == ids && GetTickCount64() < likes.refreshAt) return;
    likes.visible = ids;
    self.ScheduleLikes();
}

bool WallpaperController::ToggleLike(const std::string& id) {
    auto& self = *impl_;
    if (!self.galleryOpen || !self.Official(id) || self.PendingLike(id)) return false;
    auto* service = self.account ? self.account() : nullptr;
    if (!service || self.likeAccount.empty() || !service->SignedIn())
        return self.Fail("WALLPAPER_AUTH_REQUIRED");
    self.ClearLikeError();
    self.likes.clicks.push_back({id, !ConfirmedLike(id)});
    self.ScheduleLikes();
    return true;
}

void WallpaperController::AccountChanged(const account::Json& event) {
    auto& self = *impl_;
    auto& likes = self.likes;
    if (event.at("type") == "account-state") {
        const auto& profile = event.at("profile");
        const auto id = event.at("status") == "signed-in" && profile.is_object() ?
            profile.value("id", "") : std::string{};
        const bool paid = !id.empty() && profile.value("vip", false);
        if ((self.paidMember != paid || self.likeAccount != id) &&
            (self.state.error == "WALLPAPER_VIP_QUOTA" || self.state.error == "WALLPAPER_DOWNLOAD_QUOTA"))
            DismissDownloadError();
        self.paidMember = paid;
        if (self.likeAccount == id) return;
        self.likeAccount = id;
        if (self.Visible()) {
            self.LoadLikes();
            self.session->SetNativePageVisible(true,self.SavedItems());
            self.state.itemsVersion=++self.itemsVersion;
        } else self.memberLikes = {};
        // AccountSession cancels and re-reads the selected ID after publishing
        // this event. Neither cached hearts nor pending clicks cross identities.
        likes.cache.clear();
        likes.clicks.clear();
        likes.phase = Impl::LikePhase::Reading;
        self.ClearLikeError();
        if (self.galleryOpen) self.ScheduleLikes();
        else if (!likes.selected.empty()) self.Notify();
        return;
    }
    const bool writing = likes.phase == Impl::LikePhase::Writing;
    if ((!self.galleryOpen && !writing) || likes.selected.empty() || event.at("type") != "wallpaper-engagement-state" ||
        event.at("id") != likes.selected || event.at("busy") == true) return;

    auto& entry = likes.cache[likes.selected];
    const bool ready = event.at("status") == "ready" && event.at("likes").is_number_unsigned();
    if (ready) {
        entry.value = {event.at("likes").get<std::uint64_t>(), event.at("liked").get<bool>(), false};
        self.RememberPublicCount(likes.selected, *entry.value.count);
        if (event.contains("downloads") && event.at("downloads").is_number_unsigned())
            entry.value.downloads=event.at("downloads").get<std::uint64_t>();
        if (event.value("error",std::string{}).empty()) self.RememberLike(likes.selected,entry.value.liked);
    } else if (!writing) entry.value = {};
    entry.expires = GetTickCount64() + (ready ? LikeFreshMilliseconds : 30000);
    if (!likes.clicks.empty() && likes.clicks.front().id == likes.selected &&
        (writing || (ready && entry.value.liked == likes.clicks.front().liked))) {
        // A read racing the click may have already confirmed its target.
        likes.clicks.pop_front();
        if (!ready && self.galleryOpen) self.state.error = event.at("error") == "WALLPAPER_AUTH_REQUIRED" ?
            "WALLPAPER_AUTH_REQUIRED" : "WALLPAPER_LIKE_FAILED";
    }
    likes.phase = Impl::LikePhase::Ready;
    if (self.galleryOpen) self.ScheduleLikes();
    else {
        if (!self.Visible()) self.memberLikes = {};
        self.PersistPublicCounts();
        self.Notify(); // ReleaseIdle ends the selection outside the account callback.
    }
}

void WallpaperController::PumpLikes() {
    auto& self = *impl_;
    auto& likes = self.likes;
    if (!self.galleryOpen || !likes.posted) return;
    likes.posted = false;
    likes.refreshAt = MAXULONGLONG;
    self.TrimLikes();
    if (likes.phase == Impl::LikePhase::Writing) return;

    const auto now = GetTickCount64();
    std::string next;
    if (!likes.clicks.empty()) next = likes.clicks.front().id;
    else {
        if (!likes.selected.empty() && likes.phase == Impl::LikePhase::Reading &&
            std::find(likes.visible.begin(), likes.visible.end(), likes.selected) != likes.visible.end()) return;
        for (const auto& id : likes.visible) {
            const auto it = likes.cache.find(id);
            if (it != likes.cache.end() && it->second.expires > now)
                likes.refreshAt = std::min(likes.refreshAt, it->second.expires);
            else if (self.Official(id)) {
                next = id;
                break;
            }
        }
    }
    if (next.empty()) {
        self.PersistPublicCounts();
        self.EndSelection();
        return;
    }
    auto* service = self.account ? self.account() : nullptr;
    if (!likes.clicks.empty()) {
        if (!service || !service->SignedIn()) {
            likes.clicks.pop_front();
            self.Fail("WALLPAPER_AUTH_REQUIRED");
            self.ScheduleLikes();
            return;
        }
        // The API sets a target, never toggles blindly. Its response includes
        // both live counts, even when the card's initial GET hasn't run yet.
        likes.selected = next;
        likes.phase = Impl::LikePhase::Writing;
        if (!service->SetWallpaperLike(next, likes.clicks.front().liked)) {
            likes.phase = Impl::LikePhase::Ready;
            likes.clicks.pop_front();
            self.Fail("WALLPAPER_LIKE_FAILED");
            self.ScheduleLikes();
        }
        return;
    }
    if (!service) {
        likes.refreshAt = now + 30000;
        return;
    }
    likes.selected = next;
    likes.phase = Impl::LikePhase::Reading;
    service->HandleWallpaper({Action::Stats, next});
}

void WallpaperController::SetQuotaHandler(std::function<bool()> handler) {
    impl_->quotaHandler = std::move(handler);
}

void WallpaperController::DismissDownloadError() {
    impl_->ClearLikeError();
    impl_->state.quotaHandled = false;
    if (!impl_->showingDownloadError) return;
    impl_->showingDownloadError = false;
    impl_->dismissedDownloadError = true;
    impl_->state.error.clear();
}

bool WallpaperController::Download(const std::string& id) { return impl_->Send(Action::Download, id); }
bool WallpaperController::Cancel(const std::string& id) { return impl_->Send(Action::CancelDownload, id); }
bool WallpaperController::Remove(const std::string& id) { return impl_->Send(Action::Remove, id); }

bool WallpaperController::Apply(const std::string& id, std::uint64_t display) {
    return impl_->Send(display ? Action::Apply : Action::ApplyAll, id, display);
}

bool WallpaperController::Stop(std::uint64_t display) {
    return impl_->Send(display ? Action::Stop : Action::StopAll, {}, display);
}

bool WallpaperController::Pause(std::uint64_t display, bool paused) {
    const auto action = paused ? Action::Pause : Action::Resume;
    if (display) return impl_->Send(action, {}, display);
    bool sent = false;
    for (const auto& screen : impl_->state.displays)
        if (!screen.wallpaperId.empty() && impl_->Send(action, {}, screen.id)) sent = true;
    return sent;
}

} // namespace lume::remake
