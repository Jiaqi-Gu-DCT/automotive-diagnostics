#pragma once

#include "uds/types.hpp"

#include <string>

namespace uds::storage {

std::uint32_t crc32(const Byte* data, std::size_t length);
std::uint32_t crc32Update(std::uint32_t previous, const Byte* data, std::size_t length);
bool readFile(const std::string& path, Bytes& output, std::string& error);
// Writes a temporary file, fsyncs it, then atomically renames it over path.
bool atomicWriteFile(const std::string& path, const Bytes& data, std::string& error);
void appendCrc(Bytes& data);
bool verifyCrc(const Bytes& data);

} // namespace uds::storage
