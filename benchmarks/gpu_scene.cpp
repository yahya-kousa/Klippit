#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <stdexcept>
#include <thread>

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

namespace {
constexpr char scene[] = R"hlsl(
cbuffer Scene : register(b0) {
    float2 resolution;
    float seconds;
    uint steps;
};

float4 VSMain(uint id : SV_VertexID) : SV_Position {
    return float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0, 1);
}

float distanceToOrbs(float3 p) {
    float3 cell = floor(p / 2.0);
    float3 local = p - 2.0 * cell - 1.0;
    local.y -= 0.25 * sin(seconds * 1.7 + dot(cell, float3(0.9, 1.5, 0.3)));
    return length(local) - 0.44;
}

float4 PSMain(float4 position : SV_Position) : SV_Target {
    float2 uv = (2 * position.xy - resolution) / resolution.y;
    float3 origin = float3(0.45 * sin(seconds), 0.35 * cos(seconds), 0.21 * seconds);
    float3 ray = normalize(float3(uv, 1.5));
    float3 fog = float3(0.006, 0.009, 0.024);
    float travel = 0;
    float light = 0;
    // Keep the step budget fixed so motion does not change the loop trip count.
    [loop]
    for (uint i = 0; i < steps; ++i) {
        float3 p = origin + ray * travel;
        float d = distanceToOrbs(p);
        float glow = exp(-8 * abs(d)) / (1 + travel * travel * 0.12);
        fog += glow * (0.5 + 0.5 * cos(p.x * 0.8 + p.z * 0.35 + float3(0, 2, 4))) * 0.075;
        light += glow * 0.01;
        travel += max(abs(d), 0.07);
    }
    float grid = 0.02 * sin(position.x * 0.29 + seconds * 3)
                      * sin(position.y * 0.31 - seconds * 4);
    return float4(saturate(sqrt(fog) + light + grid), 1);
}
)hlsl";

void check(HRESULT result, const char *operation)
{
    if (FAILED(result)) {
        std::fprintf(stderr, "%s failed (HRESULT 0x%08lx)\n", operation, static_cast<unsigned long>(result));
        throw std::runtime_error(operation);
    }
}

ComPtr<ID3DBlob> shader(const char *entry, const char *profile)
{
    ComPtr<ID3DBlob> bytecode, errors;
    const auto result = D3DCompile(scene, sizeof(scene) - 1, nullptr, nullptr, nullptr,
        entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &bytecode, &errors);
    if (FAILED(result) && errors)
        std::fputs(static_cast<const char *>(errors->GetBufferPointer()), stderr);
    check(result, entry);
    return bytecode;
}

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_DESTROY || (message == WM_KEYDOWN && wparam == VK_ESCAPE)) {
        PostQuitMessage(0);
        return 0;
    }
    if (message == WM_SETCURSOR) {
        SetCursor(nullptr);
        return TRUE;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

void renderScene(int cap, int steps)
{
    SetProcessDPIAware();
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &monitor))
        throw std::runtime_error("Could not find the primary display");
    const auto &rect = monitor.rcMonitor;
    const auto width = rect.right - rect.left;
    const auto height = rect.bottom - rect.top;
    WNDCLASSW windowClass{};
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.lpfnWndProc = windowProc;
    windowClass.lpszClassName = L"KlippitBenchmarkScene";
    if (!RegisterClassW(&windowClass)) throw std::runtime_error("RegisterClassW failed");
    const HWND window = CreateWindowExW(WS_EX_TOPMOST, windowClass.lpszClassName, L"Klippit GPU benchmark",
        WS_POPUP, rect.left, rect.top, width, height, nullptr, nullptr, windowClass.hInstance, nullptr);
    if (!window) throw std::runtime_error("CreateWindowExW failed");

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &device, nullptr, &context), "Create D3D11 hardware device");
    ComPtr<IDXGIDevice> dxgiDevice;
    check(device.As(&dxgiDevice), "Get DXGI device");
    ComPtr<IDXGIAdapter> adapter;
    check(dxgiDevice->GetAdapter(&adapter), "Get DXGI adapter");
    ComPtr<IDXGIFactory2> factory;
    check(adapter->GetParent(IID_PPV_ARGS(factory.GetAddressOf())), "Get DXGI factory");
    ComPtr<IDXGIFactory5> factory5;
    BOOL tearing = FALSE;
    if (SUCCEEDED(factory.As(&factory5))) {
        if (FAILED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))))
            tearing = FALSE;
    }

    DXGI_SWAP_CHAIN_DESC1 swapDesc{};
    swapDesc.Width = width;
    swapDesc.Height = height;
    swapDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapDesc.SampleDesc.Count = 1;
    swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapDesc.BufferCount = 2;
    swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    swapDesc.Flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    ComPtr<IDXGISwapChain1> swap;
    check(factory->CreateSwapChainForHwnd(device.Get(), window, &swapDesc, nullptr, nullptr, &swap),
        "Create flip-model swap chain");
    check(factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER), "Disable exclusive fullscreen toggle");

    ComPtr<ID3D11Texture2D> backBuffer;
    check(swap->GetBuffer(0, IID_PPV_ARGS(backBuffer.GetAddressOf())), "Get back buffer");
    ComPtr<ID3D11RenderTargetView> target;
    check(device->CreateRenderTargetView(backBuffer.Get(), nullptr, &target), "Create render target");
    ComPtr<ID3D11VertexShader> vertex;
    ComPtr<ID3D11PixelShader> pixel;
    const auto vs = shader("VSMain", "vs_4_0");
    const auto ps = shader("PSMain", "ps_4_0");
    check(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vertex), "Create vertex shader");
    check(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &pixel), "Create pixel shader");

    struct Scene { float width, height, time; unsigned steps; };
    Scene parameters{float(width), float(height), 0, unsigned(steps)};
    D3D11_BUFFER_DESC bufferDesc{};
    bufferDesc.ByteWidth = sizeof(Scene);
    bufferDesc.Usage = D3D11_USAGE_DEFAULT;
    bufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> constants;
    check(device->CreateBuffer(&bufferDesc, nullptr, &constants), "Create constant buffer");

    const D3D11_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
    context->RSSetViewports(1, &viewport);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vertex.Get(), nullptr, 0);
    context->PSSetShader(pixel.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
    std::unique_ptr<void, decltype(&CloseHandle)> frameTimer(
        cap ? CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                    TIMER_MODIFY_STATE | SYNCHRONIZE)
            : nullptr,
        CloseHandle);
    ShowWindow(window, SW_SHOW);
    const auto start = Clock::now();
    const auto framePeriod = cap ? std::chrono::microseconds(1000000 / cap) : std::chrono::microseconds(0);
    bool ready = false;
    for (;;) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) return;
            DispatchMessageW(&message);
        }
        const auto frameStart = Clock::now();
        parameters.time = std::chrono::duration<float>(frameStart - start).count();
        context->UpdateSubresource(constants.Get(), 0, nullptr, &parameters, 0, 0);
        context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        context->Draw(3, 0);
        check(swap->Present(0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0), "Present frame");
        if (!ready) {
            const char *pacing = frameTimer ? "high-resolution" : cap ? "sleep" : "uncapped";
            std::printf("scene_ready %ld %ld tearing=%d pacing=%s\n", width, height, tearing, pacing);
            std::fflush(stdout);
            ready = true;
        }
        if (cap) {
            const auto deadline = frameStart + framePeriod;
            const auto remaining = deadline - Clock::now();
            if (remaining <= Clock::duration::zero()) continue;
            if (frameTimer) {
                using TimerTicks = std::chrono::duration<LONGLONG, std::ratio<1, 10000000>>;
                LARGE_INTEGER due{};
                due.QuadPart = -std::chrono::ceil<TimerTicks>(remaining).count();
                if (!SetWaitableTimer(frameTimer.get(), &due, 0, nullptr, nullptr, FALSE) ||
                    WaitForSingleObject(frameTimer.get(), INFINITE) != WAIT_OBJECT_0)
                    throw std::runtime_error("Could not wait for the frame pacing timer");
            } else {
                std::this_thread::sleep_until(deadline);
            }
        }
    }
}
} // namespace

int main(int argc, char **argv)
{
    try {
        if (argc != 3) throw std::runtime_error("Usage: klippit-benchmark-scene FPS_CAP STEPS (FPS_CAP=0 for uncapped)");
        const int cap = std::stoi(argv[1]);
        const int steps = std::stoi(argv[2]);
        if (cap < 0 || cap > 1000 || steps < 1 || steps > 256)
            throw std::runtime_error("FPS_CAP must be 0-1000 and STEPS must be 1-256");
        renderScene(cap, steps);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
