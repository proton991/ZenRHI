#pragma once
#if defined(ZEN_WIN32)
#    include <Windows.h>
#    include <cstdint>

namespace zen::test::fake
{
class RHIMessageWindow
{
public:
    RHIMessageWindow()
    {
        handle = CreateWindowExW(0, L"STATIC", L"RHI message test", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                 GetModuleHandleW(nullptr), nullptr);
    }

    RHIMessageWindow(const RHIMessageWindow&)            = delete;
    RHIMessageWindow& operator=(const RHIMessageWindow&) = delete;

    ~RHIMessageWindow()
    {
        if (handle != nullptr)
        {
            DestroyWindow(handle);
        }
    }

    void Send()
    {
        DWORD_PTR reply = 0;
        SetLastError(ERROR_SUCCESS);
        const LRESULT delivered = SendMessageTimeoutW(handle, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 2000, &reply);
        if (delivered != 0)
        {
            ++deliveredCount;
        }
        else
        {
            lastError = GetLastError();
        }
    }

    HWND     handle{nullptr};
    uint32_t deliveredCount{0};
    DWORD    lastError{ERROR_SUCCESS};
};
} // namespace zen::test::fake
#endif
