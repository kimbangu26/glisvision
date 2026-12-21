#include "output.h"

#include "gpu.h"

#include <atomic>
#include <map>

namespace zu {

namespace {
std::map<HWND, bool> gCloseReq;   // fenêtres de sortie dont la fermeture est demandée

LRESULT CALLBACK outProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_KEYDOWN:
            if (w == VK_ESCAPE) gCloseReq[h] = true;
            return 0;
        case WM_LBUTTONDBLCLK:
        case WM_CLOSE:
            gCloseReq[h] = true;
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT) { SetCursor(nullptr); return TRUE; }   // pas de flèche sur l'image
            break;
        case WM_ERASEBKGND:
            return 1;
    }
    return DefWindowProcW(h, m, w, l);
}

BOOL CALLBACK monProc(HMONITOR m, HDC, LPRECT, LPARAM p) {
    auto* v = reinterpret_cast<std::vector<MonitorInfo>*>(p);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(m, &mi)) return TRUE;
    MonitorInfo x;
    x.rect = mi.rcMonitor;
    x.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    x.name = mi.szDevice;
    if (x.primary) v->insert(v->begin(), x);
    else v->push_back(x);
    return TRUE;
}

struct Placement { WINDOWPLACEMENT wp{sizeof(WINDOWPLACEMENT)}; LONG style = 0; };
std::map<HWND, Placement> gSaved;
}  // namespace

std::vector<MonitorInfo> listMonitors() {
    std::vector<MonitorInfo> v;
    EnumDisplayMonitors(nullptr, nullptr, monProc, reinterpret_cast<LPARAM>(&v));
    return v;
}

int monitorOfWindow(HWND h) {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) return 0;
    const auto v = listMonitors();
    for (size_t i = 0; i < v.size(); ++i) if (v[i].name == mi.szDevice) return int(i);
    return 0;
}

bool OutputWindow::open(GpuContext& gpu, int monitor, Content c, int w, int h) {
    close();
    const auto mons = listMonitors();
    if (mons.empty()) return false;
    monitor_ = std::max(0, std::min(monitor, int(mons.size()) - 1));
    content_ = c;
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = outProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"ZuSortie";
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        RegisterClassW(&wc);
        registered = true;
    }
    const RECT r = mons[size_t(monitor_)].rect;
    hwnd_ = CreateWindowExW(WS_EX_TOPMOST, L"ZuSortie", c == Program ? L"Zu · PROGRAM" : L"Zu · Multiview", WS_POPUP | WS_VISIBLE,
                            r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd_) return false;
    gCloseReq[hwnd_] = false;
    ComPtr<IDXGIDevice> dd;
    ComPtr<IDXGIAdapter> ad;
    ComPtr<IDXGIFactory2> fac;
    if (FAILED(gpu.device.As(&dd)) || FAILED(dd->GetAdapter(&ad)) || FAILED(ad->GetParent(IID_PPV_ARGS(&fac)))) { close(); return false; }
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = UINT(w);
    sd.Height = UINT(h);
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (FAILED(fac->CreateSwapChainForHwnd(gpu.device.Get(), hwnd_, &sd, nullptr, nullptr, &swap_))) { close(); return false; }
    fac->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);
    return true;
}

void OutputWindow::close() {
    swap_.Reset();
    if (hwnd_) {
        gCloseReq.erase(hwnd_);
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

bool OutputWindow::closeRequested() const {
    auto it = gCloseReq.find(hwnd_);
    return hwnd_ && it != gCloseReq.end() && it->second;
}

void OutputWindow::show(ID3D11DeviceContext* ctx, ID3D11Texture2D* src) {
    if (!swap_ || !src) return;
    ComPtr<ID3D11Texture2D> back;
    if (FAILED(swap_->GetBuffer(0, IID_PPV_ARGS(&back)))) return;
    ctx->CopyResource(back.Get(), src);
    swap_->Present(0, 0);   // sans attendre la synchro : la fenêtre principale garde la cadence
}

bool isFullscreen(HWND h) { return gSaved.count(h) != 0; }

void toggleFullscreen(HWND h) {
    auto it = gSaved.find(h);
    if (it != gSaved.end()) {   // retour à la fenêtre normale
        SetWindowLongW(h, GWL_STYLE, it->second.style);
        SetWindowPlacement(h, &it->second.wp);
        SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        gSaved.erase(it);
        return;
    }
    Placement p;
    p.style = GetWindowLongW(h, GWL_STYLE);
    GetWindowPlacement(h, &p.wp);
    MONITORINFO mi{sizeof mi};
    if (!GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) return;
    gSaved[h] = p;
    SetWindowLongW(h, GWL_STYLE, (p.style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
    SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                 SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
}

}  // namespace zu
