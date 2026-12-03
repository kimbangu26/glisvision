#include "gpu.h"

#include <d3d10.h>   // ID3D10Multithread

namespace zu {

bool hrOk(HRESULT hr, const char* what) {
    if (SUCCEEDED(hr)) return true;
    std::fprintf(stderr, "[erreur] %s -> HRESULT 0x%08lX\n", what, static_cast<unsigned long>(hr));
    return false;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

const char* vendorName(uint32_t v) {
    switch (v) {
        case 0x10DE: return "NVIDIA";
        case 0x8086: return "Intel";
        case 0x1002: return "AMD";
        case 0x1414: return "Microsoft (logiciel)";
        default: return "inconnu";
    }
}

std::vector<std::string> GpuContext::listAdapters() {
    std::vector<std::string> out;
    ComPtr<IDXGIFactory1> f;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return out;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d;
        a->GetDesc1(&d);
        char line[512];
        std::snprintf(line, sizeof line, "%u : %s [%s] %llu Mo VRAM", i, narrow(d.Description).c_str(), vendorName(d.VendorId),
                      static_cast<unsigned long long>(d.DedicatedVideoMemory >> 20));
        out.emplace_back(line);
        a.Reset();
    }
    return out;
}

bool GpuContext::init(int adapterIndex) {
    ComPtr<IDXGIFactory1> factory;
    ZU_TRY(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    if (adapterIndex >= 0) {
        ZU_TRY(factory->EnumAdapters1(UINT(adapterIndex), &adapter));
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   levels, 2, D3D11_SDK_VERSION, &device, nullptr, &ctx);
    if (!hrOk(hr, "D3D11CreateDevice(VIDEO_SUPPORT)")) return false;

    // Nom de l'adaptateur réellement utilisé
    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> used;
    if (SUCCEEDED(device.As(&dxgiDev)) && SUCCEEDED(dxgiDev->GetAdapter(&used))) {
        DXGI_ADAPTER_DESC d;
        used->GetDesc(&d);
        adapterName = narrow(d.Description);
        vendorId = d.VendorId;
    }

    // Media Foundation et nos fils accèdent au même contexte : protection multithread obligatoire.
    ComPtr<ID3D10Multithread> mt;
    ZU_TRY(device.As(&mt));
    mt->SetMultithreadProtected(TRUE);

    ZU_TRY(device.As(&vdev));
    ZU_TRY(ctx.As(&vctx));
    ZU_TRY(MFCreateDXGIDeviceManager(&resetToken, &mfManager));
    ZU_TRY(mfManager->ResetDevice(device.Get(), resetToken));
    return true;
}

}  // namespace zu
