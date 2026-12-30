#pragma once

#include <string_view>

namespace lume::wallpaper {

// A ticket may select a different edge, never a different file. The account
// service signs the encoded path; only the CDN has to verify the signature.
// Keep this check separate from the public URL policy used for persistent data.
inline bool IsMemberDeliveryUrl(std::string_view url, std::string_view source) noexcept {
    constexpr std::string_view origin = "https://static.sumiger.me";
    constexpr std::string_view rootOrigin = "https://sumiger.me";
    constexpr std::string_view edge = "https://vip-static.sumiger.me";
    constexpr std::string_view sign = "?lumesig=";
    constexpr std::string_view time = "&lumets=";
    if (source.substr(0, origin.size()) == origin) source.remove_prefix(origin.size());
    else if (source.substr(0, rootOrigin.size()) == rootOrigin) source.remove_prefix(rootOrigin.size());
    else return false;
    const bool allowedPath =
        source.rfind("/fakem/wallpapers/static/images/", 0) == 0 ||
        source.rfind("/fakem/wallpapers/official/videos/", 0) == 0 ||
        source.rfind("/lume/wallpapers/static/images/", 0) == 0 ||
        source.rfind("/lume/wallpapers/official/videos/", 0) == 0;
    if (!allowedPath ||
        source.back() == '/' || source.find_first_of("?#\\") != source.npos ||
        source.find("/../") != source.npos || source.find("/./") != source.npos) return false;
    for (unsigned char ch : source) if (ch <= 32 || ch >= 127) return false;
    if (url.size() != edge.size() + source.size() + sign.size() + 32 + time.size() + 10 ||
        url.substr(0, edge.size()) != edge || url.substr(edge.size(), source.size()) != source) return false;
    url.remove_prefix(edge.size() + source.size());
    return url.substr(0, sign.size()) == sign &&
        url.substr(sign.size(), 32).find_first_not_of("0123456789abcdef") == url.npos &&
        url.substr(sign.size() + 32, time.size()) == time &&
        url.substr(url.size() - 10).find_first_not_of("0123456789") == url.npos;
}

} // namespace lume::wallpaper
