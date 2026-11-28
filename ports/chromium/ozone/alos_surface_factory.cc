#include "alos_surface_factory.h"

#include "alos_window_manager.h"
#include "third_party/skia/include/core/SkCanvas.h"
#include "third_party/skia/include/core/SkImage.h"
#include "third_party/skia/include/core/SkImageInfo.h"
#include "third_party/skia/include/core/SkSurface.h"
#include "ui/gfx/vsync_provider.h"
#include "ui/ozone/public/surface_ozone_canvas.h"

namespace ui {

namespace {

class AlosCanvasSurface final : public SurfaceOzoneCanvas {
 public:
  AlosCanvasSurface(gfx::AcceleratedWidget widget, AlosWindowManager* manager)
      : widget_(widget), manager_(manager) {}

  void ResizeCanvas(const gfx::Size& viewport_size, float scale) override {
    surface_.reset();
    if (scale <= 0.0f || viewport_size.width() <= 0 ||
        viewport_size.height() <= 0) {
      return;
    }
    surface_ = SkSurfaces::Raster(
        SkImageInfo::MakeN32Premul(viewport_size.width(), viewport_size.height()));
  }

  SkCanvas* GetCanvas() override {
    return surface_ ? surface_->getCanvas() : nullptr;
  }

  void PresentCanvas(const gfx::Rect&) override {
    if (surface_)
      manager_->PostFrame(widget_, surface_->makeImageSnapshot());
  }

  std::unique_ptr<gfx::VSyncProvider> CreateVSyncProvider() override {
    return nullptr;
  }

 private:
  gfx::AcceleratedWidget widget_;
  raw_ptr<AlosWindowManager> manager_ = nullptr;
  sk_sp<SkSurface> surface_;
};

}  // namespace

AlosSurfaceFactory::AlosSurfaceFactory(AlosWindowManager* manager)
    : manager_(manager) {}
AlosSurfaceFactory::~AlosSurfaceFactory() = default;

std::vector<gl::GLImplementationParts>
AlosSurfaceFactory::GetAllowedGLImplementations() {
  return {};
}

GLOzone* AlosSurfaceFactory::GetGLOzone(
    const gl::GLImplementationParts& implementation) {
  return nullptr;
}

std::unique_ptr<SurfaceOzoneCanvas> AlosSurfaceFactory::CreateCanvasForWidget(
    gfx::AcceleratedWidget widget) {
  return std::make_unique<AlosCanvasSurface>(widget, manager_);
}

}  // namespace ui
