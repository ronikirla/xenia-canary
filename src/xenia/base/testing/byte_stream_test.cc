/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/byte_stream.h"

#include <filesystem>
#include <string>
#include <vector>

#include "third_party/catch/include/catch.hpp"

namespace xe {
namespace test {

TEST_CASE("ByteStream reports out of bounds reads and writes",
          "[base][byte_stream]") {
  uint8_t buffer[16] = {};
  ByteStream stream(buffer, sizeof(buffer));
  uint8_t value[8] = {};
  stream.Read(value, sizeof(value));
  CHECK_FALSE(stream.has_error());
  CHECK(stream.offset() == 8);

  stream.Read(value, sizeof(value) + 1);
  CHECK(stream.has_error());
  CHECK(stream.offset() == 8);

  // Once in error state, operations are no-ops.
  stream.Write<uint32_t>(0x12345678u);
  CHECK(stream.offset() == 8);
}

TEST_CASE("ByteStream string round-trip", "[base][byte_stream]") {
  std::vector<uint8_t> bytes(128);
  ByteStream writer(bytes.data(), bytes.size());
  writer.Write(std::string("hello"));
  writer.Write(std::u16string(u"world"));
  REQUIRE_FALSE(writer.has_error());

  ByteStream reader(bytes.data(), writer.offset());
  CHECK(reader.Read<std::string>() == "hello");
  CHECK(reader.Read<std::u16string>() == u"world");
  CHECK_FALSE(reader.has_error());
}

TEST_CASE("ByteStream rejects corrupt string lengths", "[base][byte_stream]") {
  uint8_t bytes[4] = {};
  ByteStream writer(bytes, sizeof(bytes));
  writer.Write<uint32_t>(0xFFFFFFFFu);
  REQUIRE_FALSE(writer.has_error());

  ByteStream reader(bytes, sizeof(bytes));
  CHECK(reader.Read<std::string>().empty());
  CHECK(reader.has_error());
}

TEST_CASE("FileByteStream writes atomically and reads back",
          "[base][byte_stream]") {
  auto directory =
      std::filesystem::temp_directory_path() / "xenia_byte_stream_test";
  std::error_code ec;
  std::filesystem::remove_all(directory, ec);
  std::filesystem::create_directories(directory, ec);
  REQUIRE_FALSE(ec);
  auto path = directory / "state.sav";

  {
    auto writer = FileByteStream::CreateForWrite(path);
    REQUIRE(writer != nullptr);
    writer->Write(std::string("first"));
    writer->Write<uint32_t>(42);
    REQUIRE_FALSE(writer->has_error());
    REQUIRE(writer->Commit());
  }

  {
    auto reader = FileByteStream::OpenForRead(path);
    REQUIRE(reader != nullptr);
    CHECK(reader->Read<std::string>() == "first");
    CHECK(reader->Read<uint32_t>() == 42);
    CHECK_FALSE(reader->has_error());

    uint32_t extra = 411;
    reader->Read(&extra, sizeof(extra));
    CHECK(reader->has_error());
  }

  // Cancelling a write must leave the existing destination intact.
  {
    auto writer = FileByteStream::CreateForWrite(path);
    REQUIRE(writer != nullptr);
    writer->Write(std::string("second"));
    writer->Cancel();
  }

  {
    auto reader = FileByteStream::OpenForRead(path);
    REQUIRE(reader != nullptr);
    CHECK(reader->Read<std::string>() == "first");
    CHECK(reader->Read<uint32_t>() == 42);
    CHECK_FALSE(reader->has_error());
  }

  std::filesystem::remove_all(directory, ec);
}

}  // namespace test
}  // namespace xe
