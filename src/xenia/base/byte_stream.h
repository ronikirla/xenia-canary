/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_BASE_BYTE_STREAM_H_
#define XENIA_BASE_BYTE_STREAM_H_

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace xe {

// Base class for reading and writing serialized state. Once an error occurs
// (such as a bounds violation or an I/O failure), the stream enters an error
// state: the first error message is kept, and all further operations are
// no-ops so callers can check has_error() once after a group of operations.
class ByteStream {
 public:
  ByteStream(uint8_t* data, size_t data_length, size_t offset = 0);
  virtual ~ByteStream();

  virtual void Advance(size_t num_bytes);
  virtual void Read(uint8_t* buf, size_t len);
  virtual void Write(const uint8_t* buf, size_t len);

  void Read(void* buf, size_t len) {
    Read(reinterpret_cast<uint8_t*>(buf), len);
  }
  void Write(const void* buf, size_t len) {
    Write(reinterpret_cast<const uint8_t*>(buf), len);
  }

  const uint8_t* data() const { return data_; }
  uint8_t* data() { return data_; }
  size_t data_length() const { return data_length_; }

  virtual size_t offset() const { return offset_; }
  virtual void set_offset(size_t offset) { offset_ = offset; }

  bool has_error() const { return !error_.empty(); }
  const std::string& error() const { return error_; }

  template <typename T>
  T Read() {
    T data{};
    Read(reinterpret_cast<uint8_t*>(&data), sizeof(T));

    return data;
  }

  template <typename T>
  void Write(T data) {
    Write(reinterpret_cast<const uint8_t*>(&data), sizeof(T));
  }

  void Write(const std::string& str) { Write(std::string_view(str)); }
  void Write(const std::u16string& str) { Write(std::u16string_view(str)); }

  void Write(const std::string_view str) {
    Write(uint32_t(str.length()));
    Write(str.data(), str.length() * sizeof(char));
  }

  void Write(const std::u16string_view str) {
    Write(uint32_t(str.length()));
    Write(str.data(), str.length() * sizeof(char16_t));
  }

 protected:
  void SetError(std::string error);
  // Called with a non-error stream only.
  virtual size_t bytes_remaining() const {
    return offset_ <= data_length_ ? data_length_ - offset_ : 0;
  }

  uint8_t* data_ = nullptr;
  size_t data_length_ = 0;
  size_t offset_ = 0;
  std::string error_;
};

// File-backed stream. Reads buffered data from an existing file. Writes to a
// temporary file next to the destination, which is only replaced when Commit()
// is called, so a failed or cancelled save never truncates an existing file.
class FileByteStream : public ByteStream {
 public:
  // Opens an existing file for reading. Returns null on failure.
  static std::unique_ptr<FileByteStream> OpenForRead(
      const std::filesystem::path& path);
  // Creates a temporary file next to the destination for writing. Returns null
  // on failure. Call Commit() to move it into place.
  static std::unique_ptr<FileByteStream> CreateForWrite(
      const std::filesystem::path& path);

  ~FileByteStream() override;

  using ByteStream::Read;
  using ByteStream::Write;
  void Advance(size_t num_bytes) override;
  void Read(uint8_t* buf, size_t len) override;
  void Write(const uint8_t* buf, size_t len) override;
  size_t offset() const override { return offset_; }
  void set_offset(size_t offset) override;

  // Size of the file in bytes (bytes written so far for write streams).
  uint64_t file_size() const { return file_size_; }
  bool is_write_stream() const { return write_; }

  // Flushes and closes a write stream, then atomically replaces the
  // destination path. Returns false and sets the stream error on failure.
  bool Commit();
  // Closes and removes the temporary file of a write stream.
  void Cancel();

 private:
  FileByteStream() : ByteStream(nullptr, 0) {}
  size_t bytes_remaining() const override;
  void Close();

  FILE* file_ = nullptr;
  std::filesystem::path path_;
  std::filesystem::path temp_path_;
  uint64_t file_size_ = 0;
  bool write_ = false;
  bool finalized_ = false;
};

template <>
std::string ByteStream::Read();

template <>
std::u16string ByteStream::Read();

}  // namespace xe

#endif  // XENIA_BASE_BYTE_STREAM_H_
