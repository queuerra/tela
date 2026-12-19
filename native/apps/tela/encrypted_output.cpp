#include "encrypted_output.h"

#include "core/os.h"
#include "core/parse.h"
#include "engine/media.h"
#include "output_name.h"

#include <cstdio>
#include <stdexcept>

namespace tela::cli {
namespace fs = std::filesystem;

EncryptedOutput::EncryptedOutput(const fs::path& pubkey) {
  if (pubkey.empty() || !fs::is_regular_file(pubkey))
    throw std::runtime_error("--pubkey requires an OpenPGP public key file");
  args_ = {engine::require_media_tool("gpg", "--pubkey"), "--no-options", "--batch", "--no-tty",
           "--no-default-keyring", "--recipient-file", parse::utf8_from_path(fs::absolute(pubkey)),
           "--compress-algo", "none", "--output", "-", "--encrypt"};
  (void)encrypt({});
}

std::vector<std::uint8_t> EncryptedOutput::encrypt(std::span<const std::uint8_t> bytes) const {
  os::Process proc(args_, true, true);
  auto result = proc.communicate(bytes.data(), bytes.size());
  if (result.empty()) throw std::runtime_error("--pubkey: gpg returned no ciphertext");
  return result;
}

void EncryptedOutput::write(const fs::path& dst, std::span<const std::uint8_t> bytes) const {
  if (dst.extension() != ".gpg" || bytes.empty()) throw std::runtime_error("--pubkey: invalid output");
  const auto ciphertext = encrypt(bytes);
  if (!dst.parent_path().empty()) fs::create_directories(dst.parent_path());
  auto tmp = output_name::detail::reserve_loop(dst.parent_path(), os::process_id(), [&](std::uint64_t n) {
    return ".tela-" + std::to_string(n) + ".tmp.gpg";
  });
  std::FILE* fp = os::open_file_write(tmp.path());
  if (!fp) throw std::runtime_error("--pubkey: cannot open encrypted output");
  const bool ok = std::fwrite(ciphertext.data(), 1, ciphertext.size(), fp) == ciphertext.size();
  if (std::fclose(fp) != 0 || !ok) throw std::runtime_error("--pubkey: cannot write encrypted output");
  os::atomic_replace(tmp.path(), dst);
  tmp.commit();
}

}
