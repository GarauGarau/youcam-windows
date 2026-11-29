#pragma once
#include "common.h"
#include <gdiplus.h>
namespace youcam {
class Drawing {
    Apartment apartment_;
    ULONG_PTR token_ = 0;
  public:
    Drawing();
    ~Drawing();
};
constexpr int ShadowMargin = 32;
constexpr int PlainCameraShape = 4;
constexpr double StageMinimum = .25, StageMaximum = .98;
void drawImage(Gdiplus::Graphics &, const Frame &, Gdiplus::RectF, Crop, bool mirror, bool cover);
Frame cameraTile(const Frame *, int width, int height, int shape, Crop, bool mirror,
                 const std::wstring &message = L"");
Frame topography(int width, int height, double seconds);
Frame composeStage(const Frame &terrain, const Frame *camera, Crop, bool mirror, double scale,
                   const std::wstring &message = L"");
Frame composeFullScreen(int width, int height, const Frame *camera, Crop, bool mirror,
                        const std::wstring &message = L"");
RECT stageCard(int width, int height, double scale, const Frame *, Crop);
RECT windowCameraRect(int width, int height, const CameraOverlay &);
Frame composeWindow(const Frame &window, const Frame &camera, const CameraOverlay &);
void blitFrame(HDC, const Frame &);
class CameraLayer {
    HDC dc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    void *bits_ = nullptr;
    SIZE size_{};
  public:
    CameraLayer() = default;
    CameraLayer(const CameraLayer &) = delete;
    CameraLayer &operator=(const CameraLayer &) = delete;
    ~CameraLayer();
    void present(HWND, const Frame &);
};
} // namespace youcam
