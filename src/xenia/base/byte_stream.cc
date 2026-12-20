/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/byte_stream.h"

#include <cerrno>
#include <cstdio>
#include <cstring>

#include "xenia/base/assert.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"

#include <fmt/format.h>

namespace xe {

ByteStream::ByteStream(uint8_t* data, size_t data_length, size_t offset)
    : data_(data), data_length_(data_length), offset_(offset) {}

ByteStream::~ByteStream() = default;

void ByteStream::SetError(std::string error) {
  if (error_.empty()) {
    error_ = std::move(error);
  }
}

void ByteStream::Advance(size_t num_bytes) {
  if (has_error()) {
    return;
  }
  if (num_bytes > bytes_remaining()) {
    SetError("Attempted to advance past the end of the stream");
    return;
  }
  offset_ += num_bytes;
}

void ByteStream::Read(uint8_t* buf, size_t len) {
  if (has_error()) {
    return;
  }
  if (len == 0) {
    return;
  }
  if (len > bytes_remaining()) {
    SetError("Attempted to read past the end of the stream");
    return;
  }
  std::memcpy(buf, data_ + offset_, len);
  offset_ += len;
}

void ByteStream::Write(const uint8_t* buf, size_t len) {
  if (has_error()) {
    return;
  }
  if (len == 0) {
    return;
  }
  if (len > bytes_remaining()) {
    SetError("Attempted to write past the end of the stream");
    return;
  }
  std::memcpy(data_ + offset_, buf, len);
  offset_ += len;
}

template <>
std::string ByteStream::Read() {
  std::string str;
  if (has_error()) {
    return str;
  }
  uint32_t len = Read<uint32_t>();
  if (has_error()) {
    return str;
  }
  if (len > bytes_remaining()) {
    SetError("String length exceeds the remaining stream length");
    return str;
  }
  str.resize(len);
  if (len) {
    Read(reinterpret_cast<uint8_t*>(&str[0]), len);
  }
  return str;
}

template <>
std::u16string ByteStream::Read() {
  std::u16string str;
  if (has_error()) {
    return str;
  }
  uint32_t len = Read<uint32_t>();
  if (has_error()) {
    return str;
  }
  if (uint64_t(len) * sizeof(char16_t) > bytes_remaining()) {
    SetError("String length exceeds the remaining stream length");
    return str;
  }
  str.resize(len);
  if (len) {
    Read(reinterpret_cast<uint8_t*>(&str[0]), len * sizeof(char16_t));
  }
  return str;
}

std::unique_ptr<FileByteStream> FileByteStream::OpenForRead(
    const std::filesystem::path& path) {
  std::unique_ptr<FileByteStream> stream(new FileByteStream());
  stream->path_ = path;
  stream->write_ = false;
  stream->file_ = xe::filesystem::OpenFile(path, "rb");
  if (!stream->file_) {
    XELOGE("Failed to open file for reading: {}", xe::path_to_utf8(path));
    return nullptr;
  }
  if (!xe::filesystem::Seek(stream->file_, 0, SEEK_END)) {
    XELOGE("Failed to determine size of file: {}", xe::path_to_utf8(path));
    stream->Close();
    return nullptr;
  }
  int64_t size = xe::filesystem::Tell(stream->file_);
  if (size < 0 || !xe::filesystem::Seek(stream->file_, 0, SEEK_SET)) {
    XELOGE("Failed to determine size of file: {}", xe::path_to_utf8(path));
    stream->Close();
    return nullptr;
  }
  stream->file_size_ = static_cast<uint64_t>(size);
  stream->data_length_ = static_cast<size_t>(stream->file_size_);
  return stream;
}

std::unique_ptr<FileByteStream> FileByteStream::CreateForWrite(
    const std::filesystem::path& path) {
  std::unique_ptr<FileByteStream> stream(new FileByteStream());
  stream->path_ = path;
  stream->temp_path_ = path;
  stream->temp_path_ += ".tmp";
  stream->write_ = true;
  xe::filesystem::CreateParentFolder(path);
  stream->file_ = xe::filesystem::OpenFile(stream->temp_path_, "wb");
  if (!stream->file_) {
    XELOGE("Failed to open file for writing: {}",
           xe::path_to_utf8(stream->temp_path_));
    return nullptr;
  }
  return stream;
}

FileByteStream::~FileByteStream() {
  if (write_ && !finalized_) {
    Cancel();
  } else {
    Close();
  }
}

void FileByteStream::Close() {
  if (file_) {
    std::fclose(file_);
    file_ = nullptr;
  }
}

size_t FileByteStream::bytes_remaining() const {
  if (write_) {
    return SIZE_MAX;
  }
  return offset_ <= file_size_ ? static_cast<size_t>(file_size_ - offset_)
                               : 0;
}

void FileByteStream::Advance(size_t num_bytes) {
  if (has_error()) {
    return;
  }
  if (!file_) {
    SetError("Attempted to advance a closed stream");
    return;
  }
  if (!write_ && num_bytes > bytes_remaining()) {
    SetError("Attempted to advance past the end of the file");
    return;
  }
  if (!xe::filesystem::Seek(file_, static_cast<int64_t>(offset_ + num_bytes),
                            SEEK_SET)) {
    SetError("Failed to seek in file");
    return;
  }
  offset_ += num_bytes;
}

void FileByteStream::Read(uint8_t* buf, size_t len) {
  if (has_error()) {
    return;
  }
  if (len == 0) {
    return;
  }
  if (!file_) {
    SetError("Attempted to read from a closed stream");
    return;
  }
  if (write_) {
    SetError("Attempted to read from a write stream");
    return;
  }
  if (len > bytes_remaining()) {
    SetError("Attempted to read past the end of the file");
    return;
  }
  size_t total_read = 0;
  while (total_read < len) {
    size_t read = std::fread(buf + total_read, 1, len - total_read, file_);
    if (read == 0) {
      SetError("Failed to read from file");
      return;
    }
    total_read += read;
  }
  offset_ += len;
}

void FileByteStream::Write(const uint8_t* buf, size_t len) {
  if (has_error()) {
    return;
  }
  if (len == 0) {
    return;
  }
  if (!file_) {
    SetError("Attempted to write to a closed stream");
    return;
  }
  if (!write_) {
    SetError("Attempted to write to a read stream");
    return;
  }
  if (std::fwrite(buf, 1, len, file_) != len) {
    SetError("Failed to write to file");
    return;
  }
  offset_ += len;
  if (offset_ > file_size_) {
    file_size_ = offset_;
  }
}

void FileByteStream::set_offset(size_t offset) {
  if (has_error()) {
    return;
  }
  if (!file_) {
    SetError("Attempted to seek a closed stream");
    return;
  }
  if (!write_ && offset > file_size_) {
    SetError("Attempted to seek past the end of the file");
    return;
  }
  if (!xe::filesystem::Seek(file_, static_cast<int64_t>(offset), SEEK_SET)) {
    SetError("Failed to seek in file");
    return;
  }
  offset_ = offset;
}

bool FileByteStream::Commit() {
  if (!write_ || finalized_) {
    return false;
  }
  finalized_ = true;
  if (has_error()) {
    Close();
    std::error_code ec;
    std::filesystem::remove(temp_path_, ec);
    return false;
  }
  bool flush_ok = std::fflush(file_) == 0 && !std::ferror(file_);
  Close();
  if (!flush_ok) {
    SetError("Failed to flush file");
    std::error_code ec;
    std::filesystem::remove(temp_path_, ec);
    return false;
  }
  std::error_code ec;
  std::filesystem::rename(temp_path_, path_, ec);
  if (ec) {
    // Some platforms refuse to replace an existing destination.
    std::error_code remove_ec;
    std::filesystem::remove(path_, remove_ec);
    ec.clear();
    std::filesystem::rename(temp_path_, path_, ec);
    if (ec) {
      SetError(fmt::format("Failed to move save file into place: {}",
                           ec.message()));
      std::error_code cleanup_ec;
      std::filesystem::remove(temp_path_, cleanup_ec);
      return false;
    }
  }
  return true;
}

void FileByteStream::Cancel() {
  Close();
  if (write_ && !finalized_) {
    std::error_code ec;
    std::filesystem::remove(temp_path_, ec);
  }
  finalized_ = true;
}

}  // namespace xe
