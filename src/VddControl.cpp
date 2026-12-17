#include "VddControl.h"

#include <windows.h>
#include <setupapi.h>

#include <array>
#include <chrono>
#include <cstring>
#include <cwchar>
#include <stdexcept>
#include <thread>

namespace
{
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;

    constexpr wchar_t PipeName[] =
        LR"(\\.\pipe\MTTVirtualDisplayPipe)";

    constexpr GUID MonitorClass = {
        0x4d36e96e, 0xe325, 0x11ce,
        {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}
    };

    bool StartsWith(
        const std::wstring& value,
        const wchar_t* prefix)
    {
        const auto length = wcslen(prefix);

        return value.size() >= length &&
            _wcsnicmp(value.c_str(), prefix, length) == 0;
    }

    struct Handle
    {
        HANDLE value = INVALID_HANDLE_VALUE;

        ~Handle()
        {
            if (value != INVALID_HANDLE_VALUE &&
                value != nullptr)
            {
                CloseHandle(value);
            }
        }

        Handle() = default;
        Handle(const Handle&) = delete;
        Handle& operator=(const Handle&) = delete;
    };

    struct DeviceList
    {
        HDEVINFO value = INVALID_HANDLE_VALUE;

        ~DeviceList()
        {
            if (value != INVALID_HANDLE_VALUE)
                SetupDiDestroyDeviceInfoList(value);
        }
    };

    std::wstring Error(
        const wchar_t* operation,
        DWORD code)
    {
        return std::wstring(operation) +
            L" (Win32 " +
            std::to_wstring(code) +
            L")";
    }

    DWORD Connect(Handle& pipe)
    {
        const auto deadline = Clock::now() + 3s;

        for (;;)
        {
            pipe.value = CreateFileW(
                PipeName,
                GENERIC_READ | GENERIC_WRITE,
                0,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED,
                nullptr
            );

            if (pipe.value != INVALID_HANDLE_VALUE)
                break;

            const DWORD error = GetLastError();

            if (error != ERROR_PIPE_BUSY &&
                error != ERROR_FILE_NOT_FOUND)
            {
                return error;
            }

            if (Clock::now() >= deadline)
                return ERROR_TIMEOUT;

            std::this_thread::sleep_for(50ms);
        }

        DWORD mode = PIPE_READMODE_MESSAGE;

        if (!SetNamedPipeHandleState(
                pipe.value,
                &mode,
                nullptr,
                nullptr))
        {
            return GetLastError();
        }

        return ERROR_SUCCESS;
    }

    struct Operation
    {
        HANDLE pipe;
        Handle event;
        OVERLAPPED ov{};

        bool pending = false;
        DWORD bytes = 0;
        DWORD status = ERROR_SUCCESS;

        explicit Operation(HANDLE p) : pipe(p)
        {
            event.value = CreateEventW(
                nullptr,
                TRUE,
                FALSE,
                nullptr
            );

            if (!event.value)
                throw std::runtime_error("CreateEvent failed");

            ov.hEvent = event.value;
        }

        ~Operation()
        {
            if (pending)
            {
                CancelIoEx(pipe, &ov);

                DWORD ignored = 0;

                GetOverlappedResult(
                    pipe,
                    &ov,
                    &ignored,
                    TRUE
                );
            }
        }

        Operation(const Operation&) = delete;
        Operation& operator=(const Operation&) = delete;

        void BeginRead(void* data, DWORD size)
        {
            Reset();

            const BOOL ok = ReadFile(
                pipe,
                data,
                size,
                &bytes,
                &ov
            );

            FinishStart(ok);
        }

        void BeginWrite(const void* data, DWORD size)
        {
            Reset();

            const BOOL ok = WriteFile(
                pipe,
                data,
                size,
                &bytes,
                &ov
            );

            FinishStart(ok);
        }

        DWORD Wait(DWORD timeout)
        {
            if (!pending)
                return status;

            const DWORD result =
                WaitForSingleObject(event.value, timeout);

            if (result == WAIT_TIMEOUT)
                return ERROR_TIMEOUT;

            if (result != WAIT_OBJECT_0)
                return GetLastError();

            const BOOL ok = GetOverlappedResult(
                pipe,
                &ov,
                &bytes,
                FALSE
            );

            status = ok
                ? ERROR_SUCCESS
                : GetLastError();

            if (status != ERROR_IO_INCOMPLETE)
                pending = false;

            return status;
        }

        void Reset()
        {
            ResetEvent(event.value);

            ov = {};
            ov.hEvent = event.value;

            bytes = 0;
            status = ERROR_SUCCESS;
        }

        void FinishStart(BOOL ok)
        {
            if (ok)
            {
                const BOOL completed =
                    GetOverlappedResult(
                        pipe,
                        &ov,
                        &bytes,
                        FALSE
                    );

                status = completed
                    ? ERROR_SUCCESS
                    : GetLastError();

                pending =
                    status == ERROR_IO_INCOMPLETE;
            }
            else
            {
                status = GetLastError();
                pending = status == ERROR_IO_PENDING;
            }
        }
    };

    DWORD WriteCommand(
        HANDLE pipe,
        const std::wstring& command)
    {
        Operation write(pipe);

        const auto size = static_cast<DWORD>(
            command.size() * sizeof(wchar_t)
        );

        // UTF-16LE, no terminator.
        write.BeginWrite(command.data(), size);

        const DWORD error = write.Wait(3000);

        if (error != ERROR_SUCCESS)
            return error;

        return write.bytes == size
            ? ERROR_SUCCESS
            : ERROR_WRITE_FAULT;
    }
}

namespace vdd
{
    bool IsVirtualMonitor(const std::wstring& id)
    {
        return
            StartsWith(id, L"DISPLAY\\MTT1337\\") ||
            StartsWith(id, L"MONITOR\\MTT1337") ||
            StartsWith(id, LR"(\\?\DISPLAY#MTT1337#)");
    }

    unsigned CountPresent()
    {
        DeviceList devices;

        devices.value = SetupDiGetClassDevsW(
            &MonitorClass,
            nullptr,
            nullptr,
            DIGCF_PRESENT
        );

        if (devices.value == INVALID_HANDLE_VALUE)
        {
            throw std::runtime_error(
                "Monitor enumeration failed"
            );
        }

        unsigned count = 0;

        for (DWORD i = 0;; ++i)
        {
            SP_DEVINFO_DATA info{};
            info.cbSize = sizeof(info);

            if (!SetupDiEnumDeviceInfo(
                    devices.value,
                    i,
                    &info))
            {
                if (GetLastError() == ERROR_NO_MORE_ITEMS)
                    break;

                throw std::runtime_error(
                    "Monitor enumeration failed"
                );
            }

            wchar_t id[512]{};

            if (!SetupDiGetDeviceInstanceIdW(
                    devices.value,
                    &info,
                    id,
                    ARRAYSIZE(id),
                    nullptr))
            {
                throw std::runtime_error(
                    "Monitor instance ID query failed"
                );
            }

            if (IsVirtualMonitor(id))
                ++count;
        }

        return count;
    }

    Result Ping()
    {
        Handle pipe;

        DWORD error = Connect(pipe);

        if (error != ERROR_SUCCESS)
        {
            return {
                false,
                Error(L"Cannot connect to VDD", error)
            };
        }

        std::array<char, 65536> buffer{};

        Operation read(pipe.value);

        // Start reading BEFORE sending the command.
        read.BeginRead(
            buffer.data(),
            static_cast<DWORD>(buffer.size())
        );

        if (!read.pending &&
            read.status != ERROR_SUCCESS)
        {
            return {
                false,
                Error(L"Cannot start VDD read", read.status)
            };
        }

        error = WriteCommand(pipe.value, L"PING");

        if (error != ERROR_SUCCESS)
        {
            return {
                false,
                Error(L"Cannot send PING", error)
            };
        }

        const auto deadline = Clock::now() + 3s;

        for (;;)
        {
            error = read.Wait(100);

            if (error == ERROR_TIMEOUT &&
                Clock::now() < deadline)
            {
                continue;
            }

            if (error != ERROR_SUCCESS)
            {
                return {
                    false,
                    Error(L"No PONG received", error)
                };
            }

            if (read.bytes == 4 &&
                std::memcmp(buffer.data(), "PONG", 4) == 0)
            {
                return {
                    true,
                    L"VDD online (PONG)"
                };
            }

            if (read.bytes == 0 ||
                Clock::now() >= deadline)
            {
                return {
                    false,
                    L"No PONG received"
                };
            }

            read.BeginRead(
                buffer.data(),
                static_cast<DWORD>(buffer.size())
            );
        }
    }

    Result SetDisplayCount(
        unsigned expected,
        unsigned count)
    {
        if (count < MinDisplays ||
            count > MaxDisplays)
        {
            return {
                false,
                L"Display count is outside the application limit"
            };
        }

        const unsigned before = CountPresent();

        if (before == count)
        {
            return {
                true,
                L"Requested display count already present"
            };
        }

        if (before != expected)
        {
            return {
                false,
                L"Display count changed outside vscreen; "
                L"refresh and try again"
            };
        }

        Handle pipe;

        DWORD error = Connect(pipe);

        if (error != ERROR_SUCCESS)
        {
            return {
                false,
                Error(L"Cannot connect to VDD", error)
            };
        }

        std::array<char, 65536> buffer{};

        Operation read(pipe.value);

        read.BeginRead(
            buffer.data(),
            static_cast<DWORD>(buffer.size())
        );

        if (!read.pending &&
            read.status != ERROR_SUCCESS)
        {
            return {
                false,
                Error(L"Cannot start VDD read", read.status)
            };
        }

        error = WriteCommand(
            pipe.value,
            L"SETDISPLAYCOUNT " + std::to_wstring(count)
        );

        if (error != ERROR_SUCCESS)
        {
            return {
                false,
                Error(
                    L"SETDISPLAYCOUNT write failed; verify topology",
                    error
                )
            };
        }

        // SETDISPLAYCOUNT does not return a confirmed ACK.
        // Verify actual PnP monitor topology instead.

        const auto deadline = Clock::now() + 10s;

        unsigned consecutive = 0;
        unsigned actual = 0;

        bool reading = true;

        do
        {
            if (reading)
            {
                const DWORD result = read.Wait(0);

                if (result == ERROR_SUCCESS &&
                    read.bytes > 0)
                {
                    read.BeginRead(
                        buffer.data(),
                        static_cast<DWORD>(buffer.size())
                    );
                }
                else if (result != ERROR_TIMEOUT)
                {
                    reading = false;
                }
            }

            actual = CountPresent();

            consecutive = actual == count
                ? consecutive + 1
                : 0;

            if (consecutive >= 3)
            {
                return {
                    true,
                    L"Present virtual monitors: " +
                    std::to_wstring(actual)
                };
            }

            std::this_thread::sleep_for(150ms);

        } while (Clock::now() < deadline);

        return {
            false,
            L"Requested " + std::to_wstring(count) +
            L", observed " + std::to_wstring(actual) +
            L". Command was not retried."
        };
    }
}