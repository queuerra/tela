#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace tela::cli {

class EncryptedOutput {
 public:
  explicit EncryptedOutput(const std::filesystem::path& pubkey);
  void write(const std::filesystem::path& dst, std::span<const std::uint8_t> bytes) const;

 private:
  std::vector<std::uint8_t> encrypt(std::span<const std::uint8_t> bytes) const;
  std::vector<std::string> args_;
};

}
