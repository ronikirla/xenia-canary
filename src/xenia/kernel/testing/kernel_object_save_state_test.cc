/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <cstdint>
#include <vector>

#include "third_party/catch/include/catch.hpp"
#include "xenia/base/byte_stream.h"
#include "xenia/kernel/testing/kernel_state_test.h"
#include "xenia/kernel/xobject.h"
#include "xenia/kernel/xtimer.h"

namespace xe {
namespace kernel {
namespace test {

TEST_CASE("XTimer save/restore preserves object state",
          "[kernel][save_state]") {
  KernelStateTest fixture;
  KernelState* kernel_state = fixture.kernel_state();
  auto object_table = kernel_state->object_table();

  auto timer = object_ref<XTimer>(new XTimer(kernel_state));
  timer->Initialize(1);
  timer->set_priority_increment(7);
  REQUIRE(timer->handles().size() == 1);
  const X_HANDLE handle = timer->handle();

  std::vector<uint8_t> object_bytes(64 * 1024);
  ByteStream object_writer(object_bytes.data(), object_bytes.size());
  REQUIRE(timer->Save(&object_writer));
  REQUIRE_FALSE(object_writer.has_error());

  std::vector<uint8_t> table_bytes(1024 * 1024);
  ByteStream table_writer(table_bytes.data(), table_bytes.size());
  REQUIRE(object_table->Save(&table_writer));
  REQUIRE_FALSE(table_writer.has_error());

  ByteStream table_reader(table_bytes.data(), table_writer.offset());
  REQUIRE(object_table->Restore(&table_reader));
  REQUIRE_FALSE(table_reader.has_error());

  ByteStream object_reader(object_bytes.data(), object_writer.offset());
  auto restored = XTimer::Restore(kernel_state, &object_reader);
  REQUIRE(restored);
  REQUIRE_FALSE(object_reader.has_error());
  CHECK(restored->handle() == handle);
  CHECK(restored->priority_increment() == 7);
  REQUIRE(restored->handles().size() == 1);
  CHECK(restored->handles()[0] == handle);
  CHECK(object_table->LookupObject<XTimer>(handle).get() == restored.get());
}

}  // namespace test
}  // namespace kernel
}  // namespace xe
