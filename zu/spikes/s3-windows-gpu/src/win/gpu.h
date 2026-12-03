// Contexte GPU partagé : périphérique D3D11 avec prise en charge vidéo + gestionnaire DXGI pour Media Foundation.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN   // évite winsock.h (v1), incompatible avec winsock2.h utilisé par SRT
#endif
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace zu {

using Microsoft::WRL::ComPtr;

// Journalisation d'un HRESULT en échec ; renvoie true si succès.
bool hrOk(HRESULT hr, const char* what);
#define ZU_TRY(expr) do { if (!::zu::hrOk((expr), #expr)) return false; } while (0)

std::string narrow(const std::wstring& w);

struct GpuContext {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    ComPtr<IMFDXGIDeviceManager> mfManager;
    UINT resetToken = 0;
    std::string adapterName;
    uint32_t vendorId = 0;

    // adapterIndex < 0 : adaptateur par défaut.
    bool init(int adapterIndex);
    static std::vector<std::string> listAdapters();
};

const char* vendorName(uint32_t vendorId);

}  // namespace zu
