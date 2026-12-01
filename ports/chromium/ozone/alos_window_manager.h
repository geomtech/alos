// ALOS out-of-tree Ozone platform metadata.
#ifndef ALOS_NATIVE_OZONE_ALOS_WINDOW_MANAGER_H_
#define ALOS_NATIVE_OZONE_ALOS_WINDOW_MANAGER_H_

#include <map>

#include <gui.h>

#include "base/containers/id_map.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/synchronization/lock.h"
#include "base/task/single_thread_task_runner.h"
#include "third_party/skia/include/core/SkRefCnt.h"
#include "ui/gfx/geometry/point.h"
#include "ui/gfx/native_widget_types.h"

class SkImage;

namespace ui {

class AlosWindow;

class AlosWindowManager {
 public:
  AlosWindowManager();
  AlosWindowManager(const AlosWindowManager&) = delete;
  AlosWindowManager& operator=(const AlosWindowManager&) = delete;
  ~AlosWindowManager();

  gfx::AcceleratedWidget AddWindow(AlosWindow* window, gui_window_t* native);
  void RemoveWindow(gfx::AcceleratedWidget widget, gui_window_t* native);
  AlosWindow* GetWindow(gfx::AcceleratedWidget widget);
  AlosWindow* GetWindowForNative(gui_window_t* native);
  gfx::AcceleratedWidget GetAcceleratedWidgetAtScreenPoint(
      const gfx::Point& point);
  void PostFrame(gfx::AcceleratedWidget widget, sk_sp<SkImage> image);

 private:
  void PresentFrame(gfx::AcceleratedWidget widget, sk_sp<SkImage> image);

  base::Lock lock_;
  base::IDMap<AlosWindow*> windows_ GUARDED_BY(lock_);
  std::map<gui_window_t*, raw_ptr<AlosWindow>> native_windows_
      GUARDED_BY(lock_);
  scoped_refptr<base::SingleThreadTaskRunner> ui_runner_ GUARDED_BY(lock_);
  base::WeakPtr<AlosWindowManager> ui_weak_ptr_ GUARDED_BY(lock_);
  base::WeakPtrFactory<AlosWindowManager> weak_factory_{this};
};

}  // namespace ui

#endif  // ALOS_NATIVE_OZONE_ALOS_WINDOW_MANAGER_H_
