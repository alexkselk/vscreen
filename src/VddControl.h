#pragma once

#include <string>

namespace vdd
{
    inline constexpr unsigned MinDisplays = 1;
    inline constexpr unsigned MaxDisplays = 8;

    struct Result
    {
        bool ok = false;
        std::wstring message;
    };

    unsigned CountPresent();

    Result Ping();

    Result SetDisplayCount(
        unsigned expected,
        unsigned count
    );

    bool IsVirtualMonitor(
        const std::wstring& deviceId
    );
}