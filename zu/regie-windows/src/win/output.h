// Sorties plein écran (comme les « External / Fullscreen output » d'un mélangeur) : une fenêtre sans bord
// qui couvre un écran entier (projecteur, télé, 2e moniteur) et montre PROGRAM ou le Multiview.
// Échap, double-clic ou Alt+F4 dans cette fenêtre la ferment. Rendu par le fil principal (même appareil D3D).
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <string>
#include <vector>

namespace zu {

using Microsoft::WRL::ComPtr;
struct GpuContext;

struct MonitorInfo {
    RECT rect{};
    bool primary = false;
    std::wstring name;
};
std::vector<MonitorInfo> listMonitors();            // écran principal en premier
int monitorOfWindow(HWND h);                         // indice dans listMonitors()

class OutputWindow {
public:
    enum Content { Program = 0, Multiview = 1 };
    ~OutputWindow() { close(); }
    bool open(GpuContext& gpu, int monitor, Content c, int w, int h);
    void close();
    bool isOpen() const { return hwnd_ != nullptr; }
    bool closeRequested() const;                      // Échap / double-clic / fermeture dans la fenêtre
    void show(ID3D11DeviceContext* ctx, ID3D11Texture2D* src);   // copie (même taille) puis présentation sans attente
    Content content() const { return content_; }
    int monitor() const { return monitor_; }

private:
    HWND hwnd_ = nullptr;
    ComPtr<IDXGISwapChain1> swap_;
    Content content_ = Program;
    int monitor_ = 0;
};

// Plein écran de la fenêtre de la régie (F11) : sans bord, sur l'écran où elle se trouve.
void toggleFullscreen(HWND h);
bool isFullscreen(HWND h);

}  // namespace zu
