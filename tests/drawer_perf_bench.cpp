// Drawer scroll frame-cost benchmark: 4K monitor @150%, ~48 desktop items, real GPU Liquid Glass path.
#include "visual/DesktopDrawerOverlay.h"

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

using namespace stagedeck;
using namespace stagedeck::visual;

int main(int argc, char** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const int items = argc > 1 ? std::atoi(argv[1]) : 48;
    const float dpi = argc > 2 ? static_cast<float>(std::atof(argv[2])) : 1.5f;
    const int frames = argc > 3 ? std::atoi(argv[3]) : 240;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int rc = 1;
    {
        DesktopDrawerOverlay drawer;
        RECT mon{ 0, 0, 3840, 2160 };
        RECT wa{ 0, 0, 3840, 2100 };
        if (!drawer.start(mon, wa, dpi, {}, true)) { std::printf("start failed\n"); return 2; }
        std::vector<DesktopBridgeRecord> recs;
        for (int i = 0; i < items; ++i) {
            DesktopBridgeRecord rec{};
            rec.item.id = L"desktop_" + std::to_wstring(i);
            rec.item.displayName = L"桌面文件名称示例_" + std::to_wstring(i + 1) + L".docx";
            rec.item.parsingPath = L"C:\Desktop\Item_" + std::to_wstring(i + 1);
            auto ico = std::make_shared<PreviewPixels>();
            ico->width = 96; ico->height = 96;
            ico->bgra.resize(96u * 96u * 4u);
            for (size_t k = 0; k + 3 < ico->bgra.size(); k += 4) {
                ico->bgra[k] = static_cast<uint8_t>(i * 7); ico->bgra[k + 1] = 160; ico->bgra[k + 2] = 60; ico->bgra[k + 3] = 255;
            }
            rec.icon = ico;
            recs.push_back(std::move(rec));
        }
        drawer.setTestExternalItems(std::move(recs));
        drawer.setStageEmptyContext(true);
        DesktopDrawerOverlay::PerfStats st{};
        if (drawer.benchmarkScrollForTest(frames, st)) {
            std::printf("items=%d dpi=%.2f frames=%d uiRedraws=%d\n", items, dpi, st.frames, st.uiRedraws);
            std::printf("avg tick=%.2fms  max tick=%.2fms  ticks>16ms=%d\n", st.tickMsTotal / st.frames, st.tickMsMax, st.ticksOver16ms);
            std::printf("avg ui raster=%.2fms (per redraw %.2fms)  avg glass render=%.2fms\n",
                st.uiMsTotal / st.frames, st.uiRedraws ? st.uiMsTotal / st.uiRedraws : 0.0, st.glassMsTotal / st.frames);
            rc = 0;
        } else {
            std::printf("benchmark failed (GPU inactive?)\n");
        }
        drawer.stop();
    }
    CoUninitialize();
    return rc;
}
