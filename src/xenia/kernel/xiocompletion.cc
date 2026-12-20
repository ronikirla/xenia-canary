/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xiocompletion.h"

#include "xenia/base/byte_stream.h"
#include "xenia/base/logging.h"

namespace xe {
namespace kernel {

XIOCompletion::XIOCompletion(KernelState* kernel_state)
    : XObject(kernel_state, kObjectType) {
  notification_semaphore_ = threading::Semaphore::Create(0, kMaxNotifications);
  assert_not_null(notification_semaphore_);
}

XIOCompletion::~XIOCompletion() = default;

void XIOCompletion::QueueNotification(IONotification& notification) {
  std::unique_lock<std::mutex> lock(notification_lock_);

  notifications_.push(notification);
  notification_semaphore_->Release(1, nullptr);
}

bool XIOCompletion::Save(ByteStream* stream) {
  if (!SaveObject(stream)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(notification_lock_);
  stream->Write<uint32_t>(static_cast<uint32_t>(notifications_.size()));
  std::queue<IONotification> notifications = notifications_;
  while (!notifications.empty()) {
    const IONotification& notification = notifications.front();
    stream->Write<uint32_t>(notification.key_context);
    stream->Write<uint32_t>(notification.apc_context);
    stream->Write<uint32_t>(notification.status);
    stream->Write<uint32_t>(notification.num_bytes);
    notifications.pop();
  }
  return !stream->has_error();
}

object_ref<XIOCompletion> XIOCompletion::Restore(KernelState* kernel_state,
                                                 ByteStream* stream) {
  auto completion = new XIOCompletion(nullptr);
  completion->kernel_state_ = kernel_state;
  if (!completion->RestoreObject(stream)) {
    delete completion;
    return nullptr;
  }

  uint32_t count = stream->Read<uint32_t>();
  if (stream->has_error() || count > kMaxNotifications) {
    completion->AbortRestore();
    return nullptr;
  }
  std::vector<IONotification> notifications(count);
  for (uint32_t i = 0; i < count; i++) {
    notifications[i].key_context = stream->Read<uint32_t>();
    notifications[i].apc_context = stream->Read<uint32_t>();
    notifications[i].status = stream->Read<uint32_t>();
    notifications[i].num_bytes = stream->Read<uint32_t>();
  }
  if (stream->has_error()) {
    completion->AbortRestore();
    return nullptr;
  }
  for (const IONotification& notification : notifications) {
    completion->notifications_.push(notification);
  }
  if (count) {
    completion->notification_semaphore_->Release(static_cast<int32_t>(count),
                                                 nullptr);
  }
  return object_ref<XIOCompletion>(completion);
}

bool XIOCompletion::WaitForNotification(const uint64_t* timeout,
                                        IONotification* notify) {
  auto ms = timeout ? std::chrono::milliseconds(TimeoutTicksToMs(*timeout))
                    : std::chrono::milliseconds::max();

  auto res = threading::Wait(notification_semaphore_.get(), false, ms);
  if (res == threading::WaitResult::kSuccess) {
    std::unique_lock<std::mutex> lock(notification_lock_);
    assert_false(notifications_.empty());

    std::memcpy(notify, &notifications_.front(), sizeof(IONotification));
    notifications_.pop();

    return true;
  }

  return false;
}

}  // namespace kernel
}  // namespace xe
