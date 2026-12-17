#include <windows.h>
#include "VddControl.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cwchar>
#include <future>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

constexpr UINT MENU_MONITOR = 1000;
constexpr UINT MENU_EXIT = 2000;
constexpr UINT MENU_RESTART = 2001;
constexpr UINT MENU_REFRESH = 2002;
constexpr UINT MENU_VDD_PING = 2003;
constexpr UINT MENU_VDD_ADD = 2004;
constexpr UINT MENU_VDD_REMOVE = 2005;

constexpr UINT NO_MONITOR =
    (std::numeric_limits<UINT>::max)();

constexpr UINT TIMER_RENDER = 1;

struct DxError
{
    HRESULT code;
};

void Check(HRESULT hr)
{
    if (FAILED(hr))
        throw DxError{hr};
}

void ShowDxError(HWND window, HRESULT hr)
{
    wchar_t message[128]{};

    swprintf_s(
        message,
        L"DirectX error: 0x%08lX",
        static_cast<unsigned long>(hr)
    );

    MessageBoxW(
        window,
        message,
        L"vscreen",
        MB_OK | MB_ICONERROR
    );
}

struct Monitor
{
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;

    DXGI_OUTPUT_DESC desc{};

    bool isVirtual = false;
};

class Application
{
public:
    HWND window = nullptr;

    std::vector<Monitor> monitors;

    ComPtr<IDXGIFactory1> factory;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;

    ComPtr<IDXGIOutputDuplication> duplication;
    ComPtr<IDXGISwapChain> swapChain;

    ComPtr<ID3D11RenderTargetView> renderTarget;
    ComPtr<ID3D11Texture2D> capturedTexture;
    ComPtr<ID3D11ShaderResourceView> capturedView;

    ComPtr<ID3D11VertexShader> vertexShader;
    ComPtr<ID3D11PixelShader> pixelShader;
    ComPtr<ID3D11SamplerState> sampler;

    UINT sourceWidth = 0;
    UINT sourceHeight = 0;

    UINT selectedMonitor = NO_MONITOR;

    std::optional<unsigned> virtualCount;
    std::future<vdd::Result> vddWork;

    std::wstring status = L"Select a monitor";

    bool topologyPending = false;
    bool vddChangesTopology = false;

    std::chrono::steady_clock::time_point topologyChanged{};

    UINT frameCount = 0;

    double fps = 0.0;

    bool ready = false;
    bool captureLost = false;

    std::chrono::steady_clock::time_point fpsStart =
        std::chrono::steady_clock::now();

    void EnumerateMonitors()
    {
        monitors.clear();

        Check(CreateDXGIFactory1(
            IID_PPV_ARGS(factory.ReleaseAndGetAddressOf())
        ));

        for (UINT a = 0;; ++a)
        {
            ComPtr<IDXGIAdapter1> adapter;

            HRESULT hr = factory->EnumAdapters1(
                a,
                adapter.GetAddressOf()
            );

            if (hr == DXGI_ERROR_NOT_FOUND)
                break;

            Check(hr);

            for (UINT o = 0;; ++o)
            {
                ComPtr<IDXGIOutput> output;

                hr = adapter->EnumOutputs(
                    o,
                    output.GetAddressOf()
                );

                if (hr == DXGI_ERROR_NOT_FOUND)
                    break;

                Check(hr);

                DXGI_OUTPUT_DESC desc{};

                Check(output->GetDesc(&desc));

                if (!desc.AttachedToDesktop)
                    continue;

                Monitor monitor;

                monitor.adapter = adapter;
                monitor.output = output;
                monitor.desc = desc;

                // Identify MTT virtual monitors by device ID.

                for (DWORD m = 0;; ++m)
                {
                    DISPLAY_DEVICEW child{};
                    child.cb = sizeof(child);

                    if (!EnumDisplayDevicesW(
                            desc.DeviceName,
                            m,
                            &child,
                            EDD_GET_DEVICE_INTERFACE_NAME))
                    {
                        break;
                    }

                    if (vdd::IsVirtualMonitor(child.DeviceID))
                    {
                        monitor.isVirtual = true;
                        break;
                    }
                }

                monitors.push_back(monitor);
            }
        }
    }

    void CreateMenuBar()
    {
        HMENU menu = CreateMenu();
        HMENU monitorMenu = CreatePopupMenu();

        for (UINT i = 0;
             i < monitors.size() &&
             i < MENU_EXIT - MENU_MONITOR;
             ++i)
        {
            const auto& d = monitors[i].desc;

            LONG width =
                d.DesktopCoordinates.right -
                d.DesktopCoordinates.left;

            LONG height =
                d.DesktopCoordinates.bottom -
                d.DesktopCoordinates.top;

            std::wstring name =
                std::wstring(
                    monitors[i].isVirtual ? L"[VDD] " : L""
                ) +
                d.DeviceName +
                L" (" +
                std::to_wstring(width) +
                L" x " +
                std::to_wstring(height) +
                L")";

            AppendMenuW(
                monitorMenu,
                MF_STRING |
                    (i == selectedMonitor ? MF_CHECKED : 0),
                MENU_MONITOR + i,
                name.c_str()
            );
        }

        AppendMenuW(
            menu,
            MF_POPUP |
                (vddWork.valid() ? MF_GRAYED : MF_ENABLED),
            reinterpret_cast<UINT_PTR>(monitorMenu),
            L"Monitor"
        );

        HMENU vddMenu = CreatePopupMenu();

        const bool busy = vddWork.valid();

        const unsigned count =
            virtualCount.value_or(0);

        const UINT addFlags =
            busy ||
            !virtualCount ||
            count >= vdd::MaxDisplays
                ? MF_GRAYED
                : MF_ENABLED;

        const UINT removeFlags =
            busy ||
            !virtualCount ||
            count <= vdd::MinDisplays
                ? MF_GRAYED
                : MF_ENABLED;

        std::wstring vddTitle = L"VDD";

        if (virtualCount)
        {
            vddTitle +=
                L" (" +
                std::to_wstring(count) +
                L")";
        }

        AppendMenuW(
            vddMenu,
            MF_STRING | addFlags,
            MENU_VDD_ADD,
            L"Add virtual monitor"
        );

        AppendMenuW(
            vddMenu,
            MF_STRING | removeFlags,
            MENU_VDD_REMOVE,
            L"Remove virtual monitor"
        );

        AppendMenuW(
            vddMenu,
            MF_SEPARATOR,
            0,
            nullptr
        );

        AppendMenuW(
            vddMenu,
            MF_STRING |
                (busy ? MF_GRAYED : MF_ENABLED),
            MENU_VDD_PING,
            L"Test connection"
        );

        AppendMenuW(
            menu,
            MF_POPUP,
            reinterpret_cast<UINT_PTR>(vddMenu),
            vddTitle.c_str()
        );

        AppendMenuW(
            menu,
            MF_STRING |
                (busy ? MF_GRAYED : MF_ENABLED),
            MENU_REFRESH,
            L"Refresh monitors"
        );

        AppendMenuW(
            menu,
            MF_STRING |
                (busy || selectedMonitor == NO_MONITOR
                    ? MF_GRAYED
                    : MF_ENABLED),
            MENU_RESTART,
            L"Restart capture"
        );

        AppendMenuW(
            menu,
            MF_STRING,
            MENU_EXIT,
            L"Exit"
        );

        HMENU oldMenu = GetMenu(window);

        SetMenu(window, menu);
        DrawMenuBar(window);

        if (oldMenu)
            DestroyMenu(oldMenu);
    }

    void ReleaseGraphics()
    {
        ready = false;

        if (context)
        {
            context->ClearState();
            context->Flush();
        }

        capturedView.Reset();
        capturedTexture.Reset();

        sampler.Reset();
        pixelShader.Reset();
        vertexShader.Reset();

        renderTarget.Reset();
        duplication.Reset();
        swapChain.Reset();

        context.Reset();
        device.Reset();

        sourceWidth = 0;
        sourceHeight = 0;
    }

    void CreateRenderTarget()
    {
        ComPtr<ID3D11Texture2D> backBuffer;

        Check(swapChain->GetBuffer(
            0,
            IID_PPV_ARGS(backBuffer.GetAddressOf())
        ));

        Check(device->CreateRenderTargetView(
            backBuffer.Get(),
            nullptr,
            renderTarget.ReleaseAndGetAddressOf()
        ));
    }

    void CreateShaders()
    {
        const char* shaderSource = R"(
            struct VertexOutput
            {
                float4 position : SV_POSITION;
                float2 uv : TEXCOORD0;
            };

            VertexOutput VSMain(uint id : SV_VertexID)
            {
                VertexOutput output;

                float2 uv = float2(
                    (id << 1) & 2,
                    id & 2
                );

                output.position = float4(
                    uv.x * 2.0 - 1.0,
                    1.0 - uv.y * 2.0,
                    0.0,
                    1.0
                );

                output.uv = uv;

                return output;
            }

            Texture2D image : register(t0);
            SamplerState imageSampler : register(s0);

            float4 PSMain(VertexOutput input) : SV_TARGET
            {
                float4 color = image.Sample(
                    imageSampler,
                    input.uv
                );

                return float4(color.rgb, 1.0);
            }
        )";

        ComPtr<ID3DBlob> vs;
        ComPtr<ID3DBlob> ps;

        Check(D3DCompile(
            shaderSource,
            strlen(shaderSource),
            nullptr,
            nullptr,
            nullptr,
            "VSMain",
            "vs_4_0",
            0,
            0,
            vs.GetAddressOf(),
            nullptr
        ));

        Check(D3DCompile(
            shaderSource,
            strlen(shaderSource),
            nullptr,
            nullptr,
            nullptr,
            "PSMain",
            "ps_4_0",
            0,
            0,
            ps.GetAddressOf(),
            nullptr
        ));

        Check(device->CreateVertexShader(
            vs->GetBufferPointer(),
            vs->GetBufferSize(),
            nullptr,
            vertexShader.GetAddressOf()
        ));

        Check(device->CreatePixelShader(
            ps->GetBufferPointer(),
            ps->GetBufferSize(),
            nullptr,
            pixelShader.GetAddressOf()
        ));

        D3D11_SAMPLER_DESC sd{};

        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;

        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;

        sd.MaxAnisotropy = 1;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;

        Check(device->CreateSamplerState(
            &sd,
            sampler.GetAddressOf()
        ));
    }

    void StartCapture(UINT index)
    {
        if (index >= monitors.size())
            return;

        ReleaseGraphics();

        selectedMonitor = index;
        captureLost = false;

        const Monitor& monitor = monitors[index];

        Check(D3D11CreateDevice(
            monitor.adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr,
            0,
            D3D11_SDK_VERSION,
            device.GetAddressOf(),
            nullptr,
            context.GetAddressOf()
        ));

        ComPtr<IDXGIOutput1> output1;

        Check(monitor.output.As(&output1));

        Check(output1->DuplicateOutput(
            device.Get(),
            duplication.GetAddressOf()
        ));

        DXGI_SWAP_CHAIN_DESC sc{};

        sc.BufferDesc.Format =
            DXGI_FORMAT_B8G8R8A8_UNORM;

        sc.SampleDesc.Count = 1;
        sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sc.BufferCount = 2;
        sc.OutputWindow = window;
        sc.Windowed = TRUE;
        sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;

        Check(factory->CreateSwapChain(
            device.Get(),
            &sc,
            swapChain.GetAddressOf()
        ));

        factory->MakeWindowAssociation(
            window,
            DXGI_MWA_NO_ALT_ENTER
        );

        CreateRenderTarget();
        CreateShaders();

        frameCount = 0;
        fps = 0.0;

        fpsStart = std::chrono::steady_clock::now();

        ready = true;
        status.clear();

        CreateMenuBar();
        UpdateTitle();
    }

    void UpdateTitle()
    {
        std::wstring title = L"vscreen 0.2";

        if (selectedMonitor < monitors.size())
        {
            title += L" | ";
            title += monitors[selectedMonitor].desc.DeviceName;
        }

        if (sourceWidth && sourceHeight)
        {
            title += L" | ";
            title += std::to_wstring(sourceWidth);
            title += L"x";
            title += std::to_wstring(sourceHeight);
        }

        if (ready)
        {
            title += L" | ";
            title += std::to_wstring(static_cast<int>(fps));
            title += L" capture FPS";
        }

        if (captureLost)
        {
            title += L" | Capture lost - select monitor again";
        }

        if (!status.empty())
        {
            title += L" | " + status;
        }

        SetWindowTextW(
            window,
            title.c_str()
        );
    }

    void RefreshDisplays()
    {
        // Monitor indices can change when topology changes.
        // Never silently switch to another monitor.

        ReleaseGraphics();

        selectedMonitor = NO_MONITOR;
        captureLost = false;
        topologyPending = false;

        EnumerateMonitors();

        try
        {
            virtualCount = vdd::CountPresent();
        }
        catch (const std::exception&)
        {
            virtualCount.reset();
        }

        CreateMenuBar();
        UpdateTitle();

        InvalidateRect(
            window,
            nullptr,
            TRUE
        );
    }

    void BeginVddWork(std::optional<unsigned> count)
    {
        if (vddWork.valid())
            return;

        if (count)
        {
            ReleaseGraphics();

            selectedMonitor = NO_MONITOR;
            captureLost = false;
        }

        status = count
            ? L"Changing virtual monitor count..."
            : L"Checking VDD...";

        const unsigned expected =
            virtualCount.value_or(0);

        vddWork = std::async(
            std::launch::async,
            [count, expected]() -> vdd::Result
            {
                try
                {
                    return count
                        ? vdd::SetDisplayCount(expected, *count)
                        : vdd::Ping();
                }
                catch (const std::exception&)
                {
                    return {
                        false,
                        L"VDD operation failed; "
                        L"verify current topology"
                    };
                }
            }
        );

        vddChangesTopology = count.has_value();

        CreateMenuBar();
        UpdateTitle();
    }

    void Tick()
    {
        using namespace std::chrono_literals;

        if (vddWork.valid() &&
            vddWork.wait_for(0ms) == std::future_status::ready)
        {
            const vdd::Result result = vddWork.get();

            status = result.message;

            if (vddChangesTopology || topologyPending)
            {
                RefreshDisplays();
            }
            else
            {
                CreateMenuBar();
                UpdateTitle();
            }

            if (!result.ok)
            {
                MessageBoxW(
                    window,
                    result.message.c_str(),
                    L"vscreen",
                    MB_OK | MB_ICONWARNING
                );
            }
        }

        if (vddWork.valid() && vddChangesTopology)
            return;

        if (topologyPending)
        {
            if (!vddWork.valid() &&
                std::chrono::steady_clock::now() -
                    topologyChanged >= 500ms)
            {
                status =
                    L"Topology changed - select a monitor";

                RefreshDisplays();
            }

            return;
        }

        Render();
    }

    void CaptureFrame()
    {
        DXGI_OUTDUPL_FRAME_INFO frameInfo{};

        ComPtr<IDXGIResource> resource;

        HRESULT hr = duplication->AcquireNextFrame(
            0,
            &frameInfo,
            resource.GetAddressOf()
        );

        if (hr == DXGI_ERROR_WAIT_TIMEOUT)
            return;

        if (hr == DXGI_ERROR_ACCESS_LOST)
        {
            ready = false;
            captureLost = true;

            UpdateTitle();

            return;
        }

        Check(hr);

        struct FrameGuard
        {
            IDXGIOutputDuplication* duplication;

            ~FrameGuard()
            {
                duplication->ReleaseFrame();
            }
        } guard{duplication.Get()};

        ComPtr<ID3D11Texture2D> frame;

        Check(resource.As(&frame));

        D3D11_TEXTURE2D_DESC desc{};

        frame->GetDesc(&desc);

        if (!capturedTexture ||
            sourceWidth != desc.Width ||
            sourceHeight != desc.Height)
        {
            capturedView.Reset();
            capturedTexture.Reset();

            sourceWidth = desc.Width;
            sourceHeight = desc.Height;

            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = 0;
            desc.MiscFlags = 0;

            Check(device->CreateTexture2D(
                &desc,
                nullptr,
                capturedTexture.GetAddressOf()
            ));

            Check(device->CreateShaderResourceView(
                capturedTexture.Get(),
                nullptr,
                capturedView.GetAddressOf()
            ));
        }

        ID3D11ShaderResourceView* nullView = nullptr;

        context->PSSetShaderResources(
            0,
            1,
            &nullView
        );

        context->CopyResource(
            capturedTexture.Get(),
            frame.Get()
        );

        ++frameCount;
    }

    void Render()
    {
        if (!ready || IsIconic(window))
            return;

        RECT rect{};

        GetClientRect(window, &rect);

        const float width =
            static_cast<float>(rect.right);

        const float height =
            static_cast<float>(rect.bottom);

        if (width <= 0 || height <= 0)
            return;

        CaptureFrame();

        if (!ready)
            return;

        const float background[4] = {
            0.025f,
            0.025f,
            0.025f,
            1.0f
        };

        context->ClearRenderTargetView(
            renderTarget.Get(),
            background
        );

        if (capturedView)
        {
            float scale = std::min(
                width / sourceWidth,
                height / sourceHeight
            );

            float drawWidth = sourceWidth * scale;
            float drawHeight = sourceHeight * scale;

            D3D11_VIEWPORT viewport{};

            viewport.TopLeftX =
                (width - drawWidth) / 2.0f;

            viewport.TopLeftY =
                (height - drawHeight) / 2.0f;

            viewport.Width = drawWidth;
            viewport.Height = drawHeight;
            viewport.MinDepth = 0.0f;
            viewport.MaxDepth = 1.0f;

            context->RSSetViewports(
                1,
                &viewport
            );

            ID3D11RenderTargetView* target =
                renderTarget.Get();

            context->OMSetRenderTargets(
                1,
                &target,
                nullptr
            );

            context->IASetPrimitiveTopology(
                D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST
            );

            context->VSSetShader(
                vertexShader.Get(),
                nullptr,
                0
            );

            context->PSSetShader(
                pixelShader.Get(),
                nullptr,
                0
            );

            ID3D11ShaderResourceView* view =
                capturedView.Get();

            ID3D11SamplerState* state =
                sampler.Get();

            context->PSSetShaderResources(
                0,
                1,
                &view
            );

            context->PSSetSamplers(
                0,
                1,
                &state
            );

            context->Draw(3, 0);
        }

        Check(swapChain->Present(1, 0));

        auto now = std::chrono::steady_clock::now();

        double elapsed =
            std::chrono::duration<double>(
                now - fpsStart
            ).count();

        if (elapsed >= 1.0)
        {
            fps = frameCount / elapsed;

            frameCount = 0;
            fpsStart = now;

            UpdateTitle();
        }
    }

    void Resize()
    {
        if (!ready || !swapChain)
            return;

        RECT rect{};

        GetClientRect(window, &rect);

        if (rect.right <= 0 || rect.bottom <= 0)
            return;

        context->OMSetRenderTargets(
            0,
            nullptr,
            nullptr
        );

        renderTarget.Reset();

        Check(swapChain->ResizeBuffers(
            0,
            0,
            0,
            DXGI_FORMAT_UNKNOWN,
            0
        ));

        CreateRenderTarget();
    }
};

Application app;

LRESULT CALLBACK WindowProc(
    HWND hwnd,
    UINT message,
    WPARAM wParam,
    LPARAM lParam
)
{
    try
    {
        switch (message)
        {
        case WM_COMMAND:
        {
            UINT command = LOWORD(wParam);

            if (command == MENU_EXIT)
            {
                SendMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            }

            if (app.vddWork.valid())
                return 0;

            if (app.topologyPending &&
                command != MENU_REFRESH)
            {
                return 0;
            }

            if (command == MENU_REFRESH)
            {
                app.status = L"Select a monitor";
                app.RefreshDisplays();

                return 0;
            }

            if (command == MENU_VDD_PING)
            {
                app.BeginVddWork(std::nullopt);
                return 0;
            }

            if (command == MENU_VDD_ADD ||
                command == MENU_VDD_REMOVE)
            {
                if (!app.virtualCount)
                    return 0;

                const unsigned count =
                    *app.virtualCount;

                if (command == MENU_VDD_ADD &&
                    count < vdd::MaxDisplays)
                {
                    app.BeginVddWork(count + 1);
                }
                else if (command == MENU_VDD_REMOVE &&
                         count > vdd::MinDisplays)
                {
                    app.BeginVddWork(count - 1);
                }

                return 0;
            }

            if (command == MENU_RESTART)
            {
                app.StartCapture(app.selectedMonitor);
                return 0;
            }

            if (command >= MENU_MONITOR &&
                command < MENU_EXIT &&
                command < MENU_MONITOR + app.monitors.size())
            {
                app.StartCapture(
                    command - MENU_MONITOR
                );

                return 0;
            }

            break;
        }

        case WM_TIMER:
            if (wParam == TIMER_RENDER)
                app.Tick();

            return 0;

        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED &&
                !app.topologyPending)
            {
                app.Resize();
            }

            return 0;

        case WM_DISPLAYCHANGE:
            app.topologyPending = true;

            app.topologyChanged =
                std::chrono::steady_clock::now();

            return 0;

        case WM_CLOSE:
            if (app.vddWork.valid())
            {
                MessageBoxW(
                    hwnd,
                    L"Wait for the VDD operation to finish.",
                    L"vscreen",
                    MB_OK | MB_ICONINFORMATION
                );

                return 0;
            }

            DestroyWindow(hwnd);

            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, TIMER_RENDER);

            app.ReleaseGraphics();

            PostQuitMessage(0);

            return 0;
        }
    }
    catch (const DxError& error)
    {
        app.ReleaseGraphics();

        app.status =
            L"Capture stopped - refresh or select monitor";

        app.CreateMenuBar();
        app.UpdateTitle();

        ShowDxError(hwnd, error.code);

        return 0;
    }
    catch (const std::exception&)
    {
        app.ReleaseGraphics();

        app.status =
            L"Operation failed - refresh monitors";

        app.UpdateTitle();

        return 0;
    }

    return DefWindowProcW(
        hwnd,
        message,
        wParam,
        lParam
    );
}

int WINAPI wWinMain(
    HINSTANCE instance,
    HINSTANCE,
    PWSTR,
    int showCommand
)
{
    try
    {
        SetProcessDpiAwarenessContext(
            DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
        );

        WNDCLASSW wc{};

        wc.lpfnWndProc = WindowProc;
        wc.hInstance = instance;
        wc.lpszClassName = L"VScreenWindow";

        wc.hCursor =
            LoadCursorW(nullptr, IDC_ARROW);

        wc.hbrBackground =
            reinterpret_cast<HBRUSH>(
                GetStockObject(BLACK_BRUSH)
            );

        if (!RegisterClassW(&wc))
            return 1;

        app.window = CreateWindowExW(
            0,
            wc.lpszClassName,
            L"vscreen 0.2",
            WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            1100,
            700,
            nullptr,
            nullptr,
            instance,
            nullptr
        );

        if (!app.window)
            return 1;

        app.RefreshDisplays();

        ShowWindow(app.window, showCommand);
        UpdateWindow(app.window);

        SetTimer(
            app.window,
            TIMER_RENDER,
            15,
            nullptr
        );

        MSG msg{};

        while (GetMessageW(
                   &msg,
                   nullptr,
                   0,
                   0) > 0)
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        return static_cast<int>(msg.wParam);
    }
    catch (const DxError& error)
    {
        ShowDxError(app.window, error.code);
        return 1;
    }
    catch (const std::exception&)
    {
        return 1;
    }
}