#include "cache/sha256.h"

#include <openssl/evp.h>

#include <memory>
#include <stdexcept>
#include <string>

namespace media_library {
namespace {

std::string hexEncode(const unsigned char *data, std::size_t size) {
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(size * 2);
  for (std::size_t i = 0; i < size; ++i) {
    out.push_back(kHex[data[i] >> 4]);
    out.push_back(kHex[data[i] & 0x0f]);
  }
  return out;
}

} // namespace

class Sha256::Impl {
public:
  Impl() : ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free) {
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
      throw std::runtime_error("cannot initialize SHA-256");
    }
  }

  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx;
  bool finished = false;
};

Sha256::Sha256() : impl_(std::make_unique<Impl>()) {}

Sha256::~Sha256() = default;

void Sha256::update(const void *data, std::size_t size) {
  if (size == 0) {
    return;
  }
  if (impl_->finished) {
    throw std::logic_error("SHA-256 context already finalized");
  }
  if (EVP_DigestUpdate(impl_->ctx.get(), data, size) != 1) {
    throw std::runtime_error("cannot update SHA-256");
  }
}

void Sha256::update(std::string_view data) {
  update(data.data(), data.size());
}

std::string Sha256::final_hex() {
  if (impl_->finished) {
    throw std::logic_error("SHA-256 context already finalized");
  }
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  if (EVP_DigestFinal_ex(impl_->ctx.get(), digest, &length) != 1) {
    throw std::runtime_error("cannot finalize SHA-256");
  }
  impl_->finished = true;
  return hexEncode(digest, length);
}

std::string sha256_hex(std::string_view data) {
  Sha256 hasher;
  hasher.update(data);
  return hasher.final_hex();
}

} // namespace media_library
