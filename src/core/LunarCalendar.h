#pragma once

#include <string>

namespace stagedeck::core {

struct LunarDayInfo {
    int lunarYear = 0;
    int lunarMonth = 0;
    int lunarDay = 0;
    bool isLeapMonth = false;
    std::wstring ganZhiYear;  // e.g. L"丙午"
    std::wstring zodiac;      // e.g. L"马"
    std::wstring monthName;   // e.g. L"十月" / L"闰六月"
    std::wstring dayName;     // e.g. L"十四"
    std::wstring solarTerm;   // e.g. L"小雪" or empty
    std::wstring holiday;     // e.g. L"春节" / L"国庆节" or empty
    std::wstring shortLabel;  // Compact label for calendar grid cell: holiday > solarTerm > (初一 ? month : day)
    bool isHolidayOrTerm = false;
};

// Pure C++ offline Chinese Lunar Calendar + 24 Solar Terms + Major Holidays (1901..2100).
LunarDayInfo computeLunarDayInfo(int year, int month, int day);

} // namespace stagedeck::core
