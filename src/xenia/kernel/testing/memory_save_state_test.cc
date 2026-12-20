/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/memory.h"

#include <cstring>
#include <vector>

#include "third_party/catch/include/catch.hpp"
#include "xenia/base/byte_stream.h"

namespace xe {
namespace test {

TEST_CASE("Heap save/restore preserves contents, protections and accounting",
          "[memory][save_state]") {
  Memory memory;
  REQUIRE(memory.Initialize());

  constexpr uint32_t address = 0x00100000;
  constexpr uint32_t page_size = 0x1000;
  constexpr uint32_t size = 3 * page_size;
  auto* heap = memory.LookupHeap(address);
  REQUIRE(heap != nullptr);
  REQUIRE(heap->AllocFixed(address, size, page_size,
                           kMemoryAllocationReserve | kMemoryAllocationCommit,
                           kMemoryProtectRead | kMemoryProtectWrite));
  std::memset(memory.TranslateVirtual(address), 0x5A, size);
  REQUIRE(heap->Protect(address, page_size, kMemoryProtectRead));
  const uint32_t saved_unreserved_pages = heap->unreserved_page_count();

  std::vector<uint8_t> bytes(8 * 1024 * 1024);
  ByteStream writer(bytes.data(), bytes.size());
  REQUIRE(heap->Save(&writer));
  REQUIRE_FALSE(writer.has_error());

  // Mutate the heap so restoring has observable effects.
  REQUIRE(heap->Protect(address, size, kMemoryProtectRead |
                                          kMemoryProtectWrite));
  std::memset(memory.TranslateVirtual(address), 0, size);
  REQUIRE(heap->Protect(address, size, kMemoryProtectRead));

  ByteStream reader(bytes.data(), writer.offset());
  REQUIRE(heap->Restore(&reader));
  REQUIRE_FALSE(reader.has_error());

  const uint8_t* restored = memory.TranslateVirtual(address);
  for (uint32_t i = 0; i < size; ++i) {
    REQUIRE(restored[i] == 0x5A);
  }
  CHECK(memory.QueryRangeAccess(address, page_size) ==
        xe::memory::PageAccess::kReadOnly);
  CHECK(memory.QueryRangeAccess(address + page_size, 2 * page_size) ==
        xe::memory::PageAccess::kReadWrite);
  CHECK(heap->unreserved_page_count() == saved_unreserved_pages);
}

}  // namespace test
}  // namespace xe
