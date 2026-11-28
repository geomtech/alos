#include "alos_window_manager.h"

#include <utility>

#include "alos_window.h"
#include "base/functional/bind.h"
#include "base/location.h"
#include "third_party/skia/include/core/SkImage.h"

namespace ui {

AlosWindowManager::AlosWindowManager() = default;
AlosWindowManager::~AlosWindowManager() = default;

gfx::AcceleratedWidget AlosWindowManager::AddWindow(AlosWindow* window,
                                                   gui_window_t* native) {
  base::AutoLock lock(lock_);
  if (!ui_runner_) {
    ui_runner_ = base::SingleThreadTaskRunner::GetCurrentDefault();
    ui_weak_ptr_ = weak_factory_.GetWeakPtr();
  }
  gfx::AcceleratedWidget widget = windows_.Add(window);
  native_windows_[native] = window;
  return widget;
}

void AlosWindowManager::RemoveWindow(gfx::AcceleratedWidget widget,
                                     gui_window_t* native) {
  base::AutoLock lock(lock_);
  windows_.Remove(widget);
  native_windows_.erase(native);
}

AlosWindow* AlosWindowManager::GetWindow(gfx::AcceleratedWidget widget) {
  base::AutoLock lock(lock_);
  return windows_.Lookup(widget);
}

AlosWindow* AlosWindowManager::GetWindowForNative(gui_window_t* native) {
  base::AutoLock lock(lock_);
  auto it = native_windows_.find(native);
  return it == native_windows_.end() ? nullptr : it->second.get();
}

void AlosWindowManager::PostFrame(gfx::AcceleratedWidget widget,
                                  sk_sp<SkImage> image) {
  if (!image)
    return;

  // Viz dessine sur son thread. Seul le thread UI touche aux surfaces libgui.
  base::AutoLock lock(lock_);
  if (ui_runner_) {
    ui_runner_->PostTask(FROM_HERE,
                         base::BindOnce(&AlosWindowManager::PresentFrame,
                                        ui_weak_ptr_, widget, std::move(image)));
  }
}

void AlosWindowManager::PresentFrame(gfx::AcceleratedWidget widget,
                                     sk_sp<SkImage> image) {
  AlosWindow* window = GetWindow(widget);
  gui_window_t* native = window ? window->native_window() : nullptr;
  // Une image peut encore arriver apres la fermeture ou le redimensionnement.
  if (!native ||
      gui_window_width(native) != static_cast<uint32_t>(image->width()) ||
      gui_window_height(native) != static_cast<uint32_t>(image->height())) {
    return;
  }
  uint32_t* pixels = gui_window_pixels(native);
  const size_t row_bytes =
      static_cast<size_t>(gui_window_stride(native)) * sizeof(*pixels);
  if (pixels &&
      image->readPixels(nullptr, image->imageInfo(), pixels, row_bytes, 0, 0)) {
    gui_present(native, nullptr);
  }
}

gfx::AcceleratedWidget AlosWindowManager::GetAcceleratedWidgetAtScreenPoint(
    const gfx::Point& point) {
  base::AutoLock lock(lock_);
  for (base::IDMap<AlosWindow*>::const_iterator it(&windows_); !it.IsAtEnd();
       it.Advance()) {
    const AlosWindow* window = it.GetCurrentValue();
    if (window && window->GetBoundsInPixels().Contains(point)) {
      return it.GetCurrentKey();
    }
  }
  return gfx::kNullAcceleratedWidget;
}

}  // namespace ui
