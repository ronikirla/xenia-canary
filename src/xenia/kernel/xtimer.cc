/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xtimer.h"

#include "third_party/date/include/date/tz.h"
#include "xenia/base/byte_stream.h"
#include "xenia/base/chrono.h"
#include "xenia/base/logging.h"
#include "xenia/cpu/thread_state.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xthread.h"

namespace xe {
namespace kernel {

XTimer::XTimer(KernelState* kernel_state)
    : XObject(kernel_state, kObjectType) {}

XTimer::~XTimer() = default;

void XTimer::Initialize(uint32_t timer_type) {
  assert_false(timer_);
  timer_type_ = timer_type;
  switch (timer_type) {
    case 0:  // NotificationTimer
      timer_ = xe::threading::Timer::CreateManualResetTimer();
      break;
    case 1:  // SynchronizationTimer
      timer_ = xe::threading::Timer::CreateSynchronizationTimer();
      break;
    default:
      assert_always();
      break;
  }
  assert_not_null(timer_);
}

X_STATUS XTimer::SetTimer(int64_t due_time, uint32_t period_ms,
                          uint32_t routine, uint32_t routine_arg, bool resume) {
  return SetTimerInternal(due_time, period_ms, routine, routine_arg, resume,
                          XThread::GetCurrentThread());
}

X_STATUS XTimer::SetTimerInternal(int64_t due_time, uint32_t period_ms,
                                  uint32_t routine, uint32_t routine_arg,
                                  bool resume, XThread* callback_thread) {
  using xe::chrono::WinSystemClock;
  using xe::chrono::XSystemClock;

  std::lock_guard<std::mutex> lock(timer_lock_);

  restore_pending_arm_ = false;

  // Stash routine for callback.
  callback_thread_ = callback_thread;
  callback_routine_ = routine;
  callback_routine_arg_ = routine_arg;
  due_time_ = due_time;
  period_ms_ = period_ms;
  is_set_ = true;

  period_ms = Clock::ScaleGuestDurationMillis(period_ms);
  WinSystemClock::time_point due_tp;
  if (due_time < 0) {
    // Any timer implementation uses absolute times eventually, convert as early
    // as possible for increased accuracy
    auto after = xe::chrono::hundrednanoseconds(-due_time);
    due_tp = date::clock_cast<WinSystemClock>(XSystemClock::now() + after);
  } else {
    auto due = XSystemClock::from_file_time(due_time);
    due_tp =
        date::clock_cast<WinSystemClock>(std::max(due, XSystemClock::now()));
  }

  // This callback will only be issued when the timer is fired.
  // Capture values by value to avoid racing with a future SetTimer() call.
  std::function<void()> callback = nullptr;
  if (callback_routine_ && callback_thread_) {
    // Keeps the thread alive for a dispatched callback
    auto cb_thread = retain_object(callback_thread_);
    auto cb_routine = callback_routine_;
    auto cb_routine_arg = callback_routine_arg_;
    auto cb_kernel_state = kernel_state();

    callback = [cb_kernel_state, cb_thread, cb_routine, cb_routine_arg]() {
      // Queue APC to call back routine with (arg, low, high).
      // It'll be executed on the thread that requested the timer.
      uint64_t time = xe::Clock::QueryGuestSystemTime();
      uint32_t time_low = static_cast<uint32_t>(time);
      uint32_t time_high = static_cast<uint32_t>(time >> 32);
      XELOGI(
          "XTimer enqueuing timer callback to {:08X}({:08X}, {:08X}, {:08X})",
          cb_routine, cb_routine_arg, time_low, time_high);

      auto enqueue = [cb_thread, cb_routine, cb_routine_arg, time_low,
                      time_high]() {
        // An exited thread takes no more APCs
        if (cb_thread->guest_object<X_KTHREAD>()->terminated) {
          return;
        }

        cb_thread->EnqueueApc(cb_routine, cb_routine_arg, time_low, time_high);
      };

      // Queuing an APC needs a guest context, which only a one-shot timer on
      // Windows has here, so otherwise hand it to the dispatch thread.
      if (cpu::ThreadState::Get()) {
        enqueue();
      } else {
        cb_kernel_state->Dispatch(std::move(enqueue));
      }
    };
  }

  bool result;
  if (!period_ms) {
    result = timer_->SetOnceAt(due_tp, std::move(callback));
  } else {
    result = timer_->SetRepeatingAt(
        due_tp, std::chrono::milliseconds(period_ms), std::move(callback));
  }

  if (resume) {
    XThread::SetLastError(X_ERROR_NOT_SUPPORTED);
    return X_STATUS_TIMER_RESUME_IGNORED;
  }

  return result ? X_STATUS_SUCCESS : X_STATUS_UNSUCCESSFUL;
}

X_STATUS XTimer::Cancel() {
  std::lock_guard<std::mutex> lock(timer_lock_);
  restore_pending_arm_ = false;
  is_set_ = false;
  return timer_->Cancel() ? X_STATUS_SUCCESS : X_STATUS_UNSUCCESSFUL;
}

bool XTimer::Save(ByteStream* stream) {
  if (!timer_ || !SaveObject(stream)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(timer_lock_);
  uint32_t callback_thread_handle =
      callback_thread_ ? callback_thread_->handle() : 0;
  stream->Write<uint32_t>(timer_type_);
  stream->Write<uint32_t>(callback_thread_handle);
  stream->Write<uint32_t>(callback_routine_);
  stream->Write<uint32_t>(callback_routine_arg_);
  stream->Write<uint8_t>(is_set_ ? 1 : 0);
  stream->Write<int64_t>(due_time_);
  stream->Write<uint32_t>(period_ms_);
  return !stream->has_error();
}

object_ref<XTimer> XTimer::Restore(KernelState* kernel_state,
                                   ByteStream* stream) {
  auto timer = new XTimer(nullptr);
  timer->kernel_state_ = kernel_state;
  if (!timer->RestoreObject(stream)) {
    delete timer;
    return nullptr;
  }

  uint32_t timer_type = stream->Read<uint32_t>();
  uint32_t callback_thread_handle = stream->Read<uint32_t>();
  uint32_t callback_routine = stream->Read<uint32_t>();
  uint32_t callback_routine_arg = stream->Read<uint32_t>();
  bool is_set = stream->Read<uint8_t>() != 0;
  int64_t due_time = stream->Read<int64_t>();
  uint32_t period_ms = stream->Read<uint32_t>();
  if (stream->has_error() || timer_type > 1) {
    timer->AbortRestore();
    return nullptr;
  }

  timer->Initialize(timer_type);
  if (!timer->timer_) {
    timer->AbortRestore();
    return nullptr;
  }
  timer->callback_routine_ = callback_routine;
  timer->callback_routine_arg_ = callback_routine_arg;

  timer->due_time_ = due_time;
  timer->period_ms_ = period_ms;
  timer->restored_callback_thread_handle_ = callback_thread_handle;
  if (callback_thread_handle) {
    auto callback_thread =
        kernel_state->object_table()->LookupObject<XThread>(
            callback_thread_handle);
    if (callback_thread) {
      timer->callback_thread_ = callback_thread.get();
    } else if (is_set && callback_routine) {
      XELOGW(
          "XTimer {:08X}: callback thread {:08X} was not restored, leaving "
          "timer unscheduled",
          timer->handle(), callback_thread_handle);
      is_set = false;
    }
  }
  timer->is_set_ = is_set;
  timer->restore_pending_arm_ = is_set;

  return object_ref<XTimer>(timer);
}

void XTimer::ArmRestoredTimer() {
  if (!restore_pending_arm_) {
    return;
  }
  restore_pending_arm_ = false;
  if (!is_set_ || !timer_) {
    return;
  }

  object_ref<XThread> callback_thread;
  if (restored_callback_thread_handle_) {
    callback_thread = kernel_state_->object_table()->LookupObject<XThread>(
        restored_callback_thread_handle_);
  }
  if (callback_routine_ && !callback_thread) {
    XELOGW(
        "XTimer {:08X}: callback thread {:08X} is unavailable; timer not "
        "rearmed",
        handle(), restored_callback_thread_handle_);
    callback_thread_ = nullptr;
    return;
  }

  SetTimerInternal(due_time_, period_ms_, callback_routine_,
                   callback_routine_arg_, false, callback_thread.get());
}

}  // namespace kernel
}  // namespace xe
