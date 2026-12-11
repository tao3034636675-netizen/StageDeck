#include "common/AppSettings.h"

#include "common/Utf8.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>

namespace stagedeck::config {
namespace {

std::wstring trimWide(const std::wstring& s) {
    size_t b = 0;
    while (b < s.size() && std::iswspace(s[b])) ++b;
    size_t e = s.size();
    while (e > b && std::iswspace(s[e - 1])) --e;
    return s.substr(b, e - b);
}

std::wstring lowerWide(std::wstring s) {
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    return s;
}

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8]{};
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

struct JsonValue {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool boolVal = false;
    double numVal = 0.0;
    std::string strVal;
    std::vector<JsonValue> arrVal;
    std::vector<std::pair<std::string, JsonValue>> objVal;

    const JsonValue* find(const char* key) const noexcept {
        if (type != Object) return nullptr;
        for (const auto& [k, v] : objVal) {
            if (k == key) return &v;
        }
        return nullptr;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string& src) : s_(src) {}

    bool parseRoot(JsonValue& out, std::string& err) {
        // Tolerate UTF-8 BOM (e.g. files edited by Notepad / PowerShell 5.1 Set-Content).
        if (pos_ == 0 && s_.size() >= 3 &&
            static_cast<unsigned char>(s_[0]) == 0xEFu &&
            static_cast<unsigned char>(s_[1]) == 0xBBu &&
            static_cast<unsigned char>(s_[2]) == 0xBFu) {
            pos_ = 3;
        }
        skipWs();
        if (!parseValue(out, err, 0)) return false;
        skipWs();
        if (pos_ != s_.size()) {
            err = "trailing characters after JSON root";
            return false;
        }
        return true;
    }

private:
    void skipWs() noexcept {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool parseValue(JsonValue& out, std::string& err, int depth) {
        if (depth > 32) {
            err = "JSON nesting too deep";
            return false;
        }
        skipWs();
        if (pos_ >= s_.size()) {
            err = "unexpected end of JSON";
            return false;
        }
        const char ch = s_[pos_];
        if (ch == '{') return parseObject(out, err, depth + 1);
        if (ch == '[') return parseArray(out, err, depth + 1);
        if (ch == '"') {
            out = JsonValue{};
            out.type = JsonValue::String;
            return parseString(out.strVal, err);
        }
        if (ch == 't' && s_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out = JsonValue{};
            out.type = JsonValue::Bool;
            out.boolVal = true;
            return true;
        }
        if (ch == 'f' && s_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out = JsonValue{};
            out.type = JsonValue::Bool;
            out.boolVal = false;
            return true;
        }
        if (ch == 'n' && s_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            out = JsonValue{};
            out.type = JsonValue::Null;
            return true;
        }
        if (ch == '-' || std::isdigit(static_cast<unsigned char>(ch))) {
            return parseNumber(out, err);
        }
        err = "unexpected character in JSON";
        return false;
    }

    bool parseString(std::string& out, std::string& err) {
        if (pos_ >= s_.size() || s_[pos_] != '"') {
            err = "expected '\"'";
            return false;
        }
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) {
                    err = "unterminated escape";
                    return false;
                }
                const char e = s_[pos_++];
                switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    auto parseHex4 = [&](uint32_t& outCp) -> bool {
                        if (pos_ + 4 > s_.size()) return false;
                        uint32_t cpVal = 0;
                        for (int k = 0; k < 4; ++k) {
                            const char h = s_[pos_++];
                            cpVal <<= 4;
                            if (h >= '0' && h <= '9') cpVal |= static_cast<uint32_t>(h - '0');
                            else if (h >= 'a' && h <= 'f') cpVal |= static_cast<uint32_t>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cpVal |= static_cast<uint32_t>(h - 'A' + 10);
                            else return false;
                        }
                        outCp = cpVal;
                        return true;
                    };
                    uint32_t cp = 0;
                    if (!parseHex4(cp)) {
                        err = "invalid \\u escape";
                        return false;
                    }
                    // Decode UTF-16 surrogate pairs into full Unicode scalar values for valid 4-byte UTF-8.
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 6 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t low = 0;
                            if (!parseHex4(low) || low < 0xDC00u || low > 0xDFFFu) {
                                err = "invalid UTF-16 low surrogate in \\u escape";
                                return false;
                            }
                            cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                        } else {
                            err = "unpaired UTF-16 high surrogate in \\u escape";
                            return false;
                        }
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        err = "unpaired UTF-16 low surrogate in \\u escape";
                        return false;
                    }
                    if (cp < 0x80u) {
                        out.push_back(static_cast<char>(cp));
                    } else if (cp < 0x800u) {
                        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                    } else if (cp < 0x10000u) {
                        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                    } else {
                        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
                        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
                        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                    }
                    break;
                }
                default:
                    err = "unknown escape sequence";
                    return false;
                }
            } else {
                out.push_back(c);
            }
        }
        err = "unterminated string";
        return false;
    }

    bool parseNumber(JsonValue& out, std::string& err) {
        const char* start = s_.data() + pos_;
        const char* limit = s_.data() + s_.size();
        double val = 0.0;
        const auto r = std::from_chars(start, limit, val, std::chars_format::general);
        if (r.ec != std::errc() || r.ptr == start || !std::isfinite(val)) {
            err = "invalid JSON number";
            return false;
        }
        pos_ += static_cast<size_t>(r.ptr - start);
        out = JsonValue{};
        out.type = JsonValue::Number;
        out.numVal = val;
        return true;
    }

    bool parseArray(JsonValue& out, std::string& err, int depth) {
        ++pos_; // skip '['
        out = JsonValue{};
        out.type = JsonValue::Array;
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        for (;;) {
            JsonValue elem;
            if (!parseValue(elem, err, depth)) return false;
            out.arrVal.push_back(std::move(elem));
            skipWs();
            if (pos_ >= s_.size()) { err = "unterminated array"; return false; }
            if (s_[pos_] == ']') { ++pos_; return true; }
            if (s_[pos_] != ',') { err = "expected ',' in array"; return false; }
            ++pos_;
        }
    }

    bool parseObject(JsonValue& out, std::string& err, int depth) {
        ++pos_; // skip '{'
        out = JsonValue{};
        out.type = JsonValue::Object;
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        for (;;) {
            skipWs();
            std::string key;
            if (!parseString(key, err)) return false;
            skipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') { err = "expected ':'"; return false; }
            ++pos_;
            JsonValue val;
            if (!parseValue(val, err, depth)) return false;
            out.objVal.emplace_back(std::move(key), std::move(val));
            skipWs();
            if (pos_ >= s_.size()) { err = "unterminated object"; return false; }
            if (s_[pos_] == '}') { ++pos_; return true; }
            if (s_[pos_] != ',') { err = "expected ',' in object"; return false; }
            ++pos_;
        }
    }

    const std::string& s_;
    size_t pos_ = 0;
};

} // namespace

void AppSettings::clampAll() noexcept {
    auto clampF = [](float& v, float lo, float hi, float def) noexcept {
        v = std::isfinite(v) ? std::clamp(v, lo, hi) : def;
    };
    clampF(edgeTriggerDelayMs, 0.0f, 500.0f, 80.0f);
    clampF(leaveHoldDelayMs, 0.0f, 2000.0f, 60.0f);
    clampF(stripZoneWidthDip, 160.0f, 480.0f, 283.333333f);
    clampF(cardMaxHeightDip, 80.0f, 260.0f, 144.666667f);
    clampF(cardGapDip, 16.0f, 120.0f, 60.0f);
    maxVisibleCards = std::clamp(maxVisibleCards, 1, 12);
    clampF(hoverScale, 1.00f, 1.40f, 1.14f);
    clampF(tiltAngleDeg, 0.0f, 60.0f, 36.0f);
    clampF(perspectiveDistanceDip, 600.0f, 4000.0f, 1563.333333f);
    clampF(animationSpeed, 0.25f, 3.0f, 1.0f);

    if (stripSide != StripSide::Left && stripSide != StripSide::Right) stripSide = StripSide::Left;
    if (static_cast<int>(stripMode) < 0 || static_cast<int>(stripMode) > 3) stripMode = core::StripDisplayMode::AutoHide;
    if (static_cast<int>(desktopIconsMode) < 0 || static_cast<int>(desktopIconsMode) > 2) desktopIconsMode = DesktopIconsMode::Auto;
    if (static_cast<int>(multiMonitorMode) < 0 || static_cast<int>(multiMonitorMode) > 1) multiMonitorMode = MultiMonitorMode::PrimaryOnly;
    if (static_cast<int>(reducedMotionMode) < 0 || static_cast<int>(reducedMotionMode) > 2) reducedMotionMode = ReducedMotionMode::FollowSystem;
    if (static_cast<int>(topBarMode) < 0 || static_cast<int>(topBarMode) > 2) topBarMode = core::TopBarDisplayMode::HideOnFullscreen;

    if (topBarIconOrder.empty()) {
        topBarIconOrder = defaults().topBarIconOrder;
    }
    if (rightPinnedShortcuts.size() > 8) {
        rightPinnedShortcuts.resize(8);
    }
}

AppSettings AppSettings::defaults() {
    AppSettings s{};
    s.clampAll();
    return s;
}

layout::LayoutTokens AppSettings::toLayoutTokens() const noexcept {
    layout::LayoutTokens t = layout::kDefaultLayout;
    t.cardMaxHeightDip = cardMaxHeightDip;
    t.cardGapDip = cardGapDip;
    t.maxVisibleCards = maxVisibleCards;
    t.hoverScale = hoverScale;
    t.tiltAngleDeg = tiltAngleDeg;
    t.perspectiveDistanceDip = perspectiveDistanceDip;
    t.stripZoneWidthDip = stripZoneWidthDip;
    t.upperLayersAlignTop = upperLayersAlignTop;
    t.rightSide = (stripSide == StripSide::Right);
    t.blurBackgroundCards = blurBackgroundCards;
    return t;
}

motion::MotionTokens AppSettings::toMotionTokens() const noexcept {
    motion::MotionTokens m = motion::kDefaultMotion;
    m.edgeTriggerDelayMs = edgeTriggerDelayMs;
    m.leaveHoldDelayMs = leaveHoldDelayMs;
    m.speedMultiplier = animationSpeed;
    return m;
}

bool AppSettings::resolveReducedMotion() const noexcept {
    if (reducedMotionMode == ReducedMotionMode::AlwaysOn) return true;
    if (reducedMotionMode == ReducedMotionMode::AlwaysOff) return false;
    BOOL animEnabled = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animEnabled, 0)) {
        return animEnabled == FALSE;
    }
    return false;
}

bool AppSettings::isTopBarIconVisible(const std::wstring& key) const noexcept {
    for (const auto& hidden : topBarHiddenIcons) {
        if (hidden == key) return false;
    }
    return true;
}

bool serializeSettingsJson(const AppSettings& sIn, std::string& outUtf8) {
    AppSettings s = sIn;
    s.clampAll();
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::fixed << std::setprecision(4);
    oss << "{\n";
    auto putBool = [&](const char* k, bool v) {
        oss << "  " << jsonEscape(k) << ": " << (v ? "true" : "false") << ",\n";
    };
    auto putInt = [&](const char* k, int v) {
        oss << "  " << jsonEscape(k) << ": " << v << ",\n";
    };
    auto putFloat = [&](const char* k, float v) {
        oss << "  " << jsonEscape(k) << ": " << v << ",\n";
    };
    auto putWStr = [&](const char* k, const std::wstring& v) {
        oss << "  " << jsonEscape(k) << ": " << jsonEscape(wideToUtf8(v)) << ",\n";
    };
    auto putWArr = [&](const char* k, const std::vector<std::wstring>& arr, bool trailingComma = true) {
        oss << "  " << jsonEscape(k) << ": [";
        for (size_t i = 0; i < arr.size(); ++i) {
            if (i > 0) oss << ", ";
            oss << jsonEscape(wideToUtf8(arr[i]));
        }
        oss << "]" << (trailingComma ? ",\n" : "\n");
    };

    putInt("version", 1);
    putBool("enableStaging", s.enableStaging);
    putInt("stripSide", static_cast<int>(s.stripSide));
    putInt("stripMode", static_cast<int>(s.stripMode));
    putFloat("edgeTriggerDelayMs", s.edgeTriggerDelayMs);
    putFloat("leaveHoldDelayMs", s.leaveHoldDelayMs);
    putFloat("stripZoneWidthDip", s.stripZoneWidthDip);
    putFloat("cardMaxHeightDip", s.cardMaxHeightDip);
    putFloat("cardGapDip", s.cardGapDip);
    putInt("maxVisibleCards", s.maxVisibleCards);
    putFloat("hoverScale", s.hoverScale);
    putFloat("tiltAngleDeg", s.tiltAngleDeg);
    putFloat("perspectiveDistanceDip", s.perspectiveDistanceDip);
    putFloat("animationSpeed", s.animationSpeed);
    putBool("upperLayersAlignTop", s.upperLayersAlignTop);
    putBool("hoverShowTitle", s.hoverShowTitle);
    putBool("blurBackgroundCards", s.blurBackgroundCards);
    putBool("hoverFullscreenPreview", s.hoverFullscreenPreview);
    putBool("clickDesktopToStow", s.clickDesktopToStow);
    putBool("onlyShowListDoNotHide", s.onlyShowListDoNotHide);
    putBool("autoPauseBackgroundMedia", s.autoPauseBackgroundMedia);
    putInt("desktopIconsMode", static_cast<int>(s.desktopIconsMode));
    putBool("desktopDrawerOnEmptyStage", s.desktopDrawerOnEmptyStage);
    putWArr("desktopDrawerItemOrder", s.desktopDrawerItemOrder);
    putBool("rightQuickDockEnabled", s.rightQuickDockEnabled);
    putWStr("rightQuickFolderName", s.rightQuickFolderName);
    putBool("disableSnapDuringDrag", s.disableSnapDuringDrag);
    putBool("smoothGapShiftAndInsertAtGap", s.smoothGapShiftAndInsertAtGap);
    putInt("multiMonitorMode", static_cast<int>(s.multiMonitorMode));
    putBool("autoStart", s.autoStart);
    putInt("reducedMotionMode", static_cast<int>(s.reducedMotionMode));
    putWStr("toggleHotkey", s.toggleHotkey);
    putWStr("rescueHotkey", s.rescueHotkey);
    putWArr("excludedProcesses", s.excludedProcesses);
    putInt("topBarMode", static_cast<int>(s.topBarMode));
    putBool("topBarReserveWorkArea", s.topBarReserveWorkArea);
    putBool("topBarFullscreenImmersive", s.topBarFullscreenImmersive);
    putBool("topBarShowLunarCalendar", s.topBarShowLunarCalendar);
    putBool("topBarShowHolidays", s.topBarShowHolidays);
    putWArr("topBarIconOrder", s.topBarIconOrder);
    putWArr("topBarHiddenIcons", s.topBarHiddenIcons);
    putBool("lockTopBarIconOrder", s.lockTopBarIconOrder);
    oss << "  \"rightPinnedShortcuts\": [";
    if (!s.rightPinnedShortcuts.empty()) {
        oss << "\n";
        for (size_t i = 0; i < s.rightPinnedShortcuts.size(); ++i) {
            const auto& sc = s.rightPinnedShortcuts[i];
            oss << "    {\"name\": " << jsonEscape(wideToUtf8(sc.displayName))
                << ", \"exe\": " << jsonEscape(wideToUtf8(sc.exePath)) << "}";
            if (i + 1 < s.rightPinnedShortcuts.size()) oss << ",";
            oss << "\n";
        }
        oss << "  ";
    }
    oss << "]\n";
    oss << "}\n";
    outUtf8 = oss.str();
    return true;
}

bool deserializeSettingsJson(const std::string& utf8, AppSettings& out, std::string* outError) {
    JsonValue root;
    std::string err;
    JsonParser parser(utf8);
    if (!parser.parseRoot(root, err) || root.type != JsonValue::Object) {
        if (outError) *outError = err.empty() ? "root must be JSON object" : err;
        return false;
    }

    AppSettings s = AppSettings::defaults();
    auto getBool = [&](const char* k, bool& dst) {
        if (const auto* v = root.find(k); v && v->type == JsonValue::Bool) dst = v->boolVal;
    };
    auto getInt = [&](const char* k, auto& dst) {
        if (const auto* v = root.find(k); v && v->type == JsonValue::Number && std::isfinite(v->numVal)) {
            const double clamped = std::clamp(v->numVal, -1e9, 1e9);
            dst = static_cast<std::decay_t<decltype(dst)>>(std::llround(clamped));
        }
    };
    auto getFloat = [&](const char* k, float& dst) {
        if (const auto* v = root.find(k); v && v->type == JsonValue::Number) dst = static_cast<float>(v->numVal);
    };
    auto getWStr = [&](const char* k, std::wstring& dst) {
        if (const auto* v = root.find(k); v && v->type == JsonValue::String) dst = utf8ToWide(v->strVal);
    };
    auto getWArr = [&](const char* k, std::vector<std::wstring>& dst) {
        if (const auto* v = root.find(k); v && v->type == JsonValue::Array) {
            dst.clear();
            for (const auto& elem : v->arrVal) {
                if (elem.type == JsonValue::String) {
                    const std::wstring ws = trimWide(utf8ToWide(elem.strVal));
                    if (!ws.empty()) dst.push_back(ws);
                }
            }
        }
    };

    getBool("enableStaging", s.enableStaging);
    getInt("stripSide", s.stripSide);
    getInt("stripMode", s.stripMode);
    getFloat("edgeTriggerDelayMs", s.edgeTriggerDelayMs);
    getFloat("leaveHoldDelayMs", s.leaveHoldDelayMs);
    getFloat("stripZoneWidthDip", s.stripZoneWidthDip);
    getFloat("cardMaxHeightDip", s.cardMaxHeightDip);
    getFloat("cardGapDip", s.cardGapDip);
    getInt("maxVisibleCards", s.maxVisibleCards);
    getFloat("hoverScale", s.hoverScale);
    getFloat("tiltAngleDeg", s.tiltAngleDeg);
    getFloat("perspectiveDistanceDip", s.perspectiveDistanceDip);
    getFloat("animationSpeed", s.animationSpeed);
    getBool("upperLayersAlignTop", s.upperLayersAlignTop);
    getBool("hoverShowTitle", s.hoverShowTitle);
    getBool("blurBackgroundCards", s.blurBackgroundCards);
    getBool("hoverFullscreenPreview", s.hoverFullscreenPreview);
    getBool("clickDesktopToStow", s.clickDesktopToStow);
    getBool("onlyShowListDoNotHide", s.onlyShowListDoNotHide);
    getBool("autoPauseBackgroundMedia", s.autoPauseBackgroundMedia);
    getInt("desktopIconsMode", s.desktopIconsMode);
    getBool("desktopDrawerOnEmptyStage", s.desktopDrawerOnEmptyStage);
    getWArr("desktopDrawerItemOrder", s.desktopDrawerItemOrder);
    getBool("rightQuickDockEnabled", s.rightQuickDockEnabled);
    getWStr("rightQuickFolderName", s.rightQuickFolderName);
    if (s.rightQuickFolderName.empty()) s.rightQuickFolderName = L"隔空传送";
    getBool("disableSnapDuringDrag", s.disableSnapDuringDrag);
    getBool("smoothGapShiftAndInsertAtGap", s.smoothGapShiftAndInsertAtGap);
    getInt("multiMonitorMode", s.multiMonitorMode);
    getBool("autoStart", s.autoStart);
    getInt("reducedMotionMode", s.reducedMotionMode);
    getWStr("toggleHotkey", s.toggleHotkey);
    getWStr("rescueHotkey", s.rescueHotkey);
    getWArr("excludedProcesses", s.excludedProcesses);
    getInt("topBarMode", s.topBarMode);
    getBool("topBarReserveWorkArea", s.topBarReserveWorkArea);
    getBool("topBarFullscreenImmersive", s.topBarFullscreenImmersive);
    getBool("topBarShowLunarCalendar", s.topBarShowLunarCalendar);
    getBool("topBarShowHolidays", s.topBarShowHolidays);
    getWArr("topBarIconOrder", s.topBarIconOrder);
    getWArr("topBarHiddenIcons", s.topBarHiddenIcons);
    getBool("lockTopBarIconOrder", s.lockTopBarIconOrder);
    if (const auto* arr = root.find("rightPinnedShortcuts"); arr && arr->type == JsonValue::Array) {
        s.rightPinnedShortcuts.clear();
        for (const auto& elem : arr->arrVal) {
            if (elem.type != JsonValue::Object) continue;
            core::RightPinnedShortcut sc{};
            if (const auto* nv = elem.find("name"); nv && nv->type == JsonValue::String) {
                sc.displayName = trimWide(utf8ToWide(nv->strVal));
            }
            if (const auto* ev = elem.find("exe"); ev && ev->type == JsonValue::String) {
                sc.exePath = trimWide(utf8ToWide(ev->strVal));
            }
            if (sc.exePath.empty()) continue;
            sc.id = sc.exePath;
            for (wchar_t& ch : sc.id) {
                if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + 32);
            }
            if (sc.displayName.empty()) {
                sc.displayName = std::filesystem::path(sc.exePath).stem().wstring();
            }
            if (s.rightPinnedShortcuts.size() < 8) {
                s.rightPinnedShortcuts.push_back(std::move(sc));
            }
        }
    }

    s.clampAll();
    out = std::move(s);
    return true;
}

std::wstring defaultSettingsFilePath() {
    wchar_t* localAppData = nullptr;
    std::wstring base;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        base = localAppData;
        CoTaskMemFree(localAppData);
    } else {
        wchar_t buf[MAX_PATH]{};
        const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, static_cast<DWORD>(std::size(buf)));
        if (n > 0 && n < std::size(buf)) base.assign(buf, n);
    }
    if (base.empty()) base = L".";
    return (std::filesystem::path(base) / L"StageDeck" / L"settings.json").wstring();
}

bool loadSettingsFromFile(const std::wstring& path, AppSettings& out, std::string* outError) {
    std::error_code ec;
    if (path.empty() || !std::filesystem::is_regular_file(path, ec)) {
        if (outError) *outError = "file not found";
        return false;
    }
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in.is_open()) {
        if (outError) *outError = "failed to open file";
        return false;
    }
    std::string utf8((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return deserializeSettingsJson(utf8, out, outError);
}

bool saveSettingsToFile(const std::wstring& path, const AppSettings& s, std::string* outError) {
    if (path.empty()) {
        if (outError) *outError = "empty path";
        return false;
    }
    std::string utf8;
    if (!serializeSettingsJson(s, utf8)) return false;
    std::error_code ec;
    const std::filesystem::path p(path);
    if (!p.parent_path().empty()) std::filesystem::create_directories(p.parent_path(), ec);
    static std::atomic<uint32_t> tmpSeq{ 0 };
    std::filesystem::path tmp = p;
    tmp += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++tmpSeq);
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            if (outError) *outError = "failed to write temp settings file";
            return false;
        }
        out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
        out.flush();
        out.close();
        if (!out.good()) {
            std::filesystem::remove(tmp, ec);
            if (outError) *outError = "disk write error";
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(tmp, ec);
        if (outError) *outError = "atomic replace failed";
        return false;
    }
    return true;
}

bool parseSettingsHotkey(const std::wstring& spec, unsigned int& outMods, unsigned int& outVk) noexcept {
    outMods = 0;
    outVk = 0;
    std::wstring part;
    std::vector<std::wstring> tokens;
    for (wchar_t ch : spec) {
        if (ch == L'+') {
            const std::wstring t = lowerWide(trimWide(part));
            if (!t.empty()) tokens.push_back(t);
            part.clear();
        } else {
            part.push_back(ch);
        }
    }
    const std::wstring last = lowerWide(trimWide(part));
    if (!last.empty()) tokens.push_back(last);
    if (tokens.empty()) return false;

    for (size_t i = 0; i + 1 < tokens.size(); ++i) {
        const auto& m = tokens[i];
        if (m == L"ctrl" || m == L"control") outMods |= MOD_CONTROL;
        else if (m == L"alt" || m == L"menu") outMods |= MOD_ALT;
        else if (m == L"shift") outMods |= MOD_SHIFT;
        else if (m == L"win" || m == L"super") outMods |= MOD_WIN;
        else return false;
    }
    const std::wstring& key = tokens.back();
    if (key.size() == 1 && key[0] >= L'a' && key[0] <= L'z') {
        outVk = static_cast<unsigned int>('A' + (key[0] - L'a'));
    } else if (key.size() == 1 && key[0] >= L'0' && key[0] <= L'9') {
        outVk = static_cast<unsigned int>(key[0]);
    } else if (key == L"space") {
        outVk = VK_SPACE;
    } else if (key == L"tab") {
        outVk = VK_TAB;
    } else if (key.size() >= 2 && key.size() <= 3 && key[0] == L'f') {
        int fn = 0;
        for (size_t k = 1; k < key.size(); ++k) {
            if (key[k] < L'0' || key[k] > L'9') return false;
            fn = fn * 10 + static_cast<int>(key[k] - L'0');
        }
        if (fn < 1 || fn > 24) return false;
        outVk = static_cast<unsigned int>(VK_F1 + fn - 1);
    } else {
        return false;
    }
    return outMods != 0 && outVk != 0;
}

bool hotkeysConflict(const std::wstring& hotkeyA, const std::wstring& hotkeyB) noexcept {
    unsigned int ma = 0, va = 0, mb = 0, vb = 0;
    if (!parseSettingsHotkey(hotkeyA, ma, va) || !parseSettingsHotkey(hotkeyB, mb, vb)) return false;
    return ma == mb && va == vb;
}

} // namespace stagedeck::config
