#include "core/LunarCalendar.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace stagedeck::core {
namespace {

// Verified against .NET System.Globalization.ChineseLunisolarCalendar (1901..2100).
// Anchor: Gregorian 1901-02-19 == Lunar 1901-01-01.
// Bit layout per year:
//   bits  0.. 3: leap month (1..12, or 0 if none)
//   bits  4..15: 12 normal months (bit (16 - m) == 1 means 30 days, else 29)
//   bit   16   : leap month length (1 means 30 days, else 29)
constexpr std::array<uint32_t, 200> kLunarInfo = {
    0x04AE0u,0x0A570u,0x054D5u,0x0D260u,0x0D950u,0x16554u,0x056A0u,0x09AD0u,0x055D2u,0x04AE0u, // 1901..1910
    0x0A5B6u,0x0A4D0u,0x0D250u,0x1D255u,0x0B540u,0x0D6A0u,0x0ADA2u,0x095B0u,0x14977u,0x04970u, // 1911..1920
    0x0A4B0u,0x0B4B5u,0x06A50u,0x06D40u,0x1AB54u,0x02B60u,0x09570u,0x052F2u,0x04970u,0x06566u, // 1921..1930
    0x0D4A0u,0x0EA50u,0x16A95u,0x05AD0u,0x02B60u,0x186E3u,0x092E0u,0x1C8D7u,0x0C950u,0x0D4A0u, // 1931..1940
    0x1D8A6u,0x0B550u,0x056A0u,0x1A5B4u,0x025D0u,0x092D0u,0x0D2B2u,0x0A950u,0x0B557u,0x06CA0u, // 1941..1950
    0x0B550u,0x15355u,0x04DA0u,0x0A5B0u,0x14573u,0x052B0u,0x0A9A8u,0x0E950u,0x06AA0u,0x0AEA6u, // 1951..1960
    0x0AB50u,0x04B60u,0x0AAE4u,0x0A570u,0x05260u,0x0F263u,0x0D950u,0x05B57u,0x056A0u,0x096D0u, // 1961..1970
    0x04DD5u,0x04AD0u,0x0A4D0u,0x0D4D4u,0x0D250u,0x0D558u,0x0B540u,0x0B6A0u,0x195A6u,0x095B0u, // 1971..1980
    0x049B0u,0x0A974u,0x0A4B0u,0x0B27Au,0x06A50u,0x06D40u,0x0AF46u,0x0AB60u,0x09570u,0x04AF5u, // 1981..1990
    0x04970u,0x064B0u,0x074A3u,0x0EA50u,0x06B58u,0x05AC0u,0x0AB60u,0x096D5u,0x092E0u,0x0C960u, // 1991..2000
    0x0D954u,0x0D4A0u,0x0DA50u,0x07552u,0x056A0u,0x0ABB7u,0x025D0u,0x092D0u,0x0CAB5u,0x0A950u, // 2001..2010
    0x0B4A0u,0x0BAA4u,0x0AD50u,0x055D9u,0x04BA0u,0x0A5B0u,0x15176u,0x052B0u,0x0A930u,0x07954u, // 2011..2020
    0x06AA0u,0x0AD50u,0x05B52u,0x04B60u,0x0A6E6u,0x0A4E0u,0x0D260u,0x0EA65u,0x0D530u,0x05AA0u, // 2021..2030
    0x076A3u,0x096D0u,0x04AFBu,0x04AD0u,0x0A4D0u,0x1D0B6u,0x0D250u,0x0D520u,0x0DD45u,0x0B5A0u, // 2031..2040
    0x056D0u,0x055B2u,0x049B0u,0x0A577u,0x0A4B0u,0x0AA50u,0x1B255u,0x06D20u,0x0ADA0u,0x14B63u, // 2041..2050
    0x09370u,0x049F8u,0x04970u,0x064B0u,0x168A6u,0x0EA50u,0x06B20u,0x1A6C4u,0x0AAE0u,0x092E0u, // 2051..2060
    0x0D2E3u,0x0C960u,0x0D557u,0x0D4A0u,0x0DA50u,0x05D55u,0x056A0u,0x0A6D0u,0x055D4u,0x052D0u, // 2061..2070
    0x0A9B8u,0x0A950u,0x0B4A0u,0x0B6A6u,0x0AD50u,0x055A0u,0x0ABA4u,0x0A5B0u,0x052B0u,0x0B273u, // 2071..2080
    0x06930u,0x07337u,0x06AA0u,0x0AD50u,0x14B55u,0x04B60u,0x0A570u,0x054E4u,0x0D260u,0x0E968u, // 2081..2090
    0x0D520u,0x0DAA0u,0x16AA6u,0x056D0u,0x04AE0u,0x0A9D4u,0x0A4D0u,0x0D150u,0x0F252u,0x0D520u, // 2091..2100
};

int64_t daysFromCivil(int y, unsigned m, unsigned d) noexcept {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? -3 : 9)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return static_cast<int64_t>(era) * 146097LL + static_cast<int64_t>(doe) - 719468LL;
}

constexpr int lunarLeapMonth(int y) noexcept {
    return static_cast<int>(kLunarInfo[static_cast<size_t>(y - 1901)] & 0xFu);
}

constexpr int lunarLeapDays(int y) noexcept {
    if (lunarLeapMonth(y) == 0) return 0;
    return (kLunarInfo[static_cast<size_t>(y - 1901)] & 0x10000u) ? 30 : 29;
}

constexpr int lunarMonthDays(int y, int m) noexcept {
    return (kLunarInfo[static_cast<size_t>(y - 1901)] & (0x10000u >> m)) ? 30 : 29;
}

constexpr int lunarYearDays(int y) noexcept {
    int sum = 348;
    const uint32_t code = kLunarInfo[static_cast<size_t>(y - 1901)];
    for (uint32_t i = 0x8000u; i > 0x8u; i >>= 1) {
        if (code & i) ++sum;
    }
    return sum + lunarLeapDays(y);
}

constexpr std::array<int32_t, 201> buildLunarYearStartOffsets() noexcept {
    std::array<int32_t, 201> out{};
    int32_t acc = 0;
    for (int i = 0; i < 200; ++i) {
        out[static_cast<size_t>(i)] = acc;
        acc += lunarYearDays(1901 + i);
    }
    out[200] = acc;
    return out;
}

constexpr std::array<int32_t, 201> kLunarYearStartOffset = buildLunarYearStartOffsets();

constexpr int gregorianDaysInMonth(int y, int m) noexcept {
    constexpr int kDays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m != 2) return kDays[m - 1];
    const bool leap = ((y % 4 == 0) && (y % 100 != 0)) || (y % 400 == 0);
    return leap ? 29 : 28;
}

int solarTermDayOfYearMonth(int y, int n) noexcept {
    // Standard 24-solar-term offset in minutes from 1900-01-06 02:05 CST (Beijing time).
    static constexpr int kTermMinutes[24] = {
        0, 21208, 42467, 63836, 85337, 107014, 128867, 150921,
        173149, 195551, 218072, 240693, 263343, 285989, 308563, 331033,
        353350, 375494, 397447, 419210, 440795, 462224, 483532, 504758
    };
    const double baseUnixDays = static_cast<double>(daysFromCivil(1900, 1, 6)) + (2.0 * 60.0 + 5.0) / 1440.0;
    const double targetUnixDays = baseUnixDays + 365.2422 * static_cast<double>(y - 1900) +
        static_cast<double>(kTermMinutes[n]) / 1440.0;
    // CST is UTC+8; baseUnixDays is already Beijing local day fraction relative to Unix epoch midnight.
    // Convert day index since 1970-01-01 back to day-of-month for the target month.
    const int64_t termDayIndex = static_cast<int64_t>(std::floor(targetUnixDays + 1e-6));
    const int month = (n / 2) + 1;
    const int64_t monthStart = daysFromCivil(y, static_cast<unsigned>(month), 1);
    return static_cast<int>(termDayIndex - monthStart) + 1;
}

std::wstring querySolarTerm(int y, int m, int d) {
    static constexpr const wchar_t* kSolarTerms[24] = {
        L"小寒", L"大寒", L"立春", L"雨水", L"惊蛰", L"春分",
        L"清明", L"谷雨", L"立夏", L"小满", L"芒种", L"夏至",
        L"小暑", L"大暑", L"立秋", L"处暑", L"白露", L"秋分",
        L"寒露", L"霜降", L"立冬", L"小雪", L"大雪", L"冬至"
    };
    const int n0 = (m - 1) * 2;
    const int n1 = n0 + 1;
    if (d == solarTermDayOfYearMonth(y, n0)) return kSolarTerms[n0];
    if (d == solarTermDayOfYearMonth(y, n1)) return kSolarTerms[n1];
    return {};
}

std::wstring queryGregorianHoliday(int m, int d) {
    const int md = m * 100 + d;
    switch (md) {
    case 101: return L"元旦";
    case 214: return L"情人节";
    case 308: return L"妇女节";
    case 312: return L"植树节";
    case 401: return L"愚人节";
    case 501: return L"劳动节";
    case 504: return L"青年节";
    case 601: return L"儿童节";
    case 701: return L"建党节";
    case 801: return L"建军节";
    case 910: return L"教师节";
    case 1001: return L"国庆节";
    case 1224: return L"平安夜";
    case 1225: return L"圣诞节";
    default: return {};
    }
}

std::wstring queryLunarHoliday(int lunarYear, int lunarMonth, int lunarDay, bool isLeap) {
    if (isLeap) return {};
    if (lunarMonth == 1 && lunarDay == 1) return L"春节";
    if (lunarMonth == 1 && lunarDay == 15) return L"元宵";
    if (lunarMonth == 2 && lunarDay == 2) return L"龙抬头";
    if (lunarMonth == 5 && lunarDay == 5) return L"端午";
    if (lunarMonth == 7 && lunarDay == 7) return L"七夕";
    if (lunarMonth == 7 && lunarDay == 15) return L"中元";
    if (lunarMonth == 8 && lunarDay == 15) return L"中秋";
    if (lunarMonth == 9 && lunarDay == 9) return L"重阳";
    if (lunarMonth == 12 && lunarDay == 8) return L"腊八";
    if (lunarMonth == 12 && lunarDay == 23) return L"小年";
    if (lunarMonth == 12 && lunarYear >= 1901 && lunarYear <= 2100 &&
        lunarLeapMonth(lunarYear) != 12 && lunarDay == lunarMonthDays(lunarYear, 12)) {
        return L"除夕";
    }
    return {};
}

std::wstring formatLunarMonthName(int month, bool isLeap) {
    static constexpr const wchar_t* kMonths[12] = {
        L"正月", L"二月", L"三月", L"四月", L"五月", L"六月",
        L"七月", L"八月", L"九月", L"十月", L"冬月", L"腊月"
    };
    const int idx = std::clamp(month, 1, 12) - 1;
    return isLeap ? (std::wstring(L"闰") + kMonths[idx]) : kMonths[idx];
}

std::wstring formatLunarDayName(int day) {
    if (day == 10) return L"初十";
    if (day == 20) return L"二十";
    if (day == 30) return L"三十";
    static constexpr const wchar_t* kPrefix[4] = { L"初", L"十", L"廿", L"三" };
    static constexpr const wchar_t* kNum[10] = {
        L"日", L"一", L"二", L"三", L"四", L"五", L"六", L"七", L"八", L"九"
    };
    const int tens = std::clamp(day / 10, 0, 3);
    const int ones = std::clamp(day % 10, 0, 9);
    return std::wstring(kPrefix[tens]) + kNum[ones];
}

} // namespace

LunarDayInfo computeLunarDayInfo(int year, int month, int day) {
    LunarDayInfo info{};
    if (year < 1901 || year > 2100 || month < 1 || month > 12 || day < 1 || day > gregorianDaysInMonth(year, month)) {
        return info;
    }

    static const int64_t kAnchorDays = daysFromCivil(1901, 2, 19);
    int64_t offset = daysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day)) - kAnchorDays;
    if (offset < 0 || offset >= kLunarYearStartOffset[200]) {
        return info;
    }

    const auto it = std::upper_bound(kLunarYearStartOffset.begin(), kLunarYearStartOffset.end() - 1, static_cast<int32_t>(offset));
    const int yearIdx = static_cast<int>(it - kLunarYearStartOffset.begin()) - 1;
    if (yearIdx < 0 || yearIdx >= 200) return info;
    const int ly = 1901 + yearIdx;
    offset -= kLunarYearStartOffset[static_cast<size_t>(yearIdx)];

    const int leap = lunarLeapMonth(ly);
    int lm = 1;
    bool isLeap = false;
    for (int m = 1; m <= 12; ++m) {
        const int normalDays = lunarMonthDays(ly, m);
        if (offset < normalDays) {
            lm = m;
            isLeap = false;
            break;
        }
        offset -= normalDays;
        if (leap == m) {
            const int leapDays = lunarLeapDays(ly);
            if (offset < leapDays) {
                lm = m;
                isLeap = true;
                break;
            }
            offset -= leapDays;
        }
    }

    const int ld = static_cast<int>(offset) + 1;
    info.lunarYear = ly;
    info.lunarMonth = lm;
    info.lunarDay = ld;
    info.isLeapMonth = isLeap;

    static constexpr const wchar_t* kGan[10] = {
        L"甲", L"乙", L"丙", L"丁", L"戊", L"己", L"庚", L"辛", L"壬", L"癸"
    };
    static constexpr const wchar_t* kZhi[12] = {
        L"子", L"丑", L"寅", L"卯", L"辰", L"巳", L"午", L"未", L"申", L"酉", L"戌", L"亥"
    };
    static constexpr const wchar_t* kZodiac[12] = {
        L"鼠", L"牛", L"虎", L"兔", L"龙", L"蛇", L"马", L"羊", L"猴", L"鸡", L"狗", L"猪"
    };
    const int gzIdx = (ly - 4) % 60;
    const int normGz = gzIdx < 0 ? gzIdx + 60 : gzIdx;
    info.ganZhiYear = std::wstring(kGan[normGz % 10]) + kZhi[normGz % 12];
    info.zodiac = kZodiac[normGz % 12];
    info.monthName = formatLunarMonthName(lm, isLeap);
    info.dayName = formatLunarDayName(ld);

    info.solarTerm = querySolarTerm(year, month, day);
    const std::wstring lunHol = queryLunarHoliday(ly, lm, ld, isLeap);
    const std::wstring gregHol = queryGregorianHoliday(month, day);
    if (!lunHol.empty()) info.holiday = lunHol;
    else if (info.solarTerm == L"清明") info.holiday = L"清明";
    else if (!gregHol.empty()) info.holiday = gregHol;

    if (!info.holiday.empty()) {
        info.shortLabel = info.holiday;
        info.isHolidayOrTerm = true;
    } else if (!info.solarTerm.empty()) {
        info.shortLabel = info.solarTerm;
        info.isHolidayOrTerm = true;
    } else if (ld == 1) {
        info.shortLabel = info.monthName;
    } else {
        info.shortLabel = info.dayName;
    }
    return info;
}

} // namespace stagedeck::core
