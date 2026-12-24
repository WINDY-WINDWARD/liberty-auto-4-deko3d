#pragma once
/**
 * @file    rex/ui/deko3d/deko3d_queue_lock.h
 * @brief   One lock for the single DkQueue shared by the guest command ring
 *          and the presenter.
 *
 * deko3d queue operations are not thread-safe. The ring submits from the guest
 * render thread and the presenter submits/presents from the UI thread, so every
 * submission sequence (submit, signal, flush, present) and every dkQueueWaitIdle
 * that frees queue resources takes this lock.
 */

#include <mutex>

namespace rex::ui::deko3d {

inline std::mutex& QueueLock() {
  static std::mutex mutex;
  return mutex;
}

}  // namespace rex::ui::deko3d
