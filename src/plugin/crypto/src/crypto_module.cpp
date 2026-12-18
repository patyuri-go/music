#include "plugin/crypto/crypto_module.h"

#include <sol/sol.hpp>

#include <openssl/bio.h>
#include <openssl/decoder.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace musicd::plugin {
namespace {

constexpr std::size_t kMaxRandomBytes = 1024 * 1024;

sol::variadic_results reject_view(sol::state_view view, const char *code,
                                  const std::string &message,
                                  bool retryable = false) {
  sol::variadic_results out;
  out.push_back(sol::object(view.lua_state(), sol::lua_nil));
  sol::table error = view.create_table(0, 3);
  error["code"] = std::string(code);
  error["message"] = message;
  error["retryable"] = retryable;
  out.push_back(error);
  return out;
}

sol::variadic_results internal_error(sol::state_view view,
                                     const std::string &message) {
  return reject_view(view, "internal", message, false);
}

sol::variadic_results invalid_input(sol::state_view view,
                                    const std::string &message) {
  return reject_view(view, "invalid_request", message, false);
}

sol::variadic_results ok_string(sol::state_view view, const std::string &bytes) {
  sol::variadic_results out;
  lua_State *L = view.lua_state();
  lua_pushlstring(L, bytes.data(), bytes.size());
  out.push_back(sol::stack::pop<sol::object>(L));
  return out;
}

void expect_count(const sol::variadic_args &args, std::size_t expected,
                  const char *name) {
  if (args.size() != expected) {
    throw std::runtime_error(std::string(name) + " 参数数量错误");
  }
}

std::string expect_string(const sol::variadic_args &args, std::size_t index,
                          const char *what) {
  const sol::object obj = args[index];
  if (obj.get_type() != sol::type::string) {
    throw std::runtime_error(std::string(what) + " 必须是字符串");
  }
  return obj.as<std::string>();
}

lua_Integer expect_integer(lua_State *L, const sol::variadic_args &args,
                           std::size_t index, const char *what) {
  if (index >= args.size()) {
    throw std::runtime_error(std::string(what) + " 缺少参数");
  }
  const sol::object obj = args[index];
  if (obj.get_type() != sol::type::number) {
    throw std::runtime_error(std::string(what) + " 必须是整数");
  }
  sol::stack::push(L, obj);
  if (!lua_isinteger(L, -1)) {
    lua_pop(L, 1);
    throw std::runtime_error(std::string(what) + " 必须是整数");
  }
  const lua_Integer value = lua_tointeger(L, -1);
  lua_pop(L, 1);
  return value;
}

const EVP_CIPHER *aes_cipher(std::size_t key_length, bool cbc) {
  switch (key_length) {
  case 16:
    return cbc ? EVP_aes_128_cbc() : EVP_aes_128_ecb();
  case 24:
    return cbc ? EVP_aes_192_cbc() : EVP_aes_192_ecb();
  case 32:
    return cbc ? EVP_aes_256_cbc() : EVP_aes_256_ecb();
  default:
    return nullptr;
  }
}

using CipherCtxPtr =
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;

sol::variadic_results aes_crypt(sol::state_view view, const std::string &key,
                                const std::string *iv,
                                const std::string &data, bool encrypt,
                                bool cbc) {
  if (key.size() != 16 && key.size() != 24 && key.size() != 32) {
    throw std::runtime_error("key 长度必须是 16、24 或 32 字节");
  }
  if (cbc) {
    if (iv == nullptr || iv->size() != 16) {
      throw std::runtime_error("iv 长度必须是 16 字节");
    }
  }
  if (!encrypt) {
    if (data.empty() || data.size() % 16 != 0) {
      return invalid_input(view, "密文长度必须是 16 的正整数倍");
    }
  }

  const EVP_CIPHER *cipher = aes_cipher(key.size(), cbc);
  if (cipher == nullptr) {
    return internal_error(view, "不支持的 AES 密钥长度");
  }
  CipherCtxPtr ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  if (!ctx) {
    return internal_error(view, "无法创建 AES 上下文");
  }
  ERR_clear_error();
  const auto *iv_ptr =
      cbc ? reinterpret_cast<const unsigned char *>(iv->data()) : nullptr;
  if (EVP_CipherInit_ex(ctx.get(), cipher, nullptr,
                        reinterpret_cast<const unsigned char *>(key.data()),
                        iv_ptr, encrypt ? 1 : 0) != 1 ||
      EVP_CIPHER_CTX_set_padding(ctx.get(), 1) != 1) {
    ERR_clear_error();
    return internal_error(view, "初始化 AES 失败");
  }

  std::string output;
  if (data.size() > std::numeric_limits<std::size_t>::max() - 32) {
    return internal_error(view, "AES 数据过长");
  }
  output.resize(data.size() + 32);
  std::size_t input_offset = 0;
  std::size_t output_offset = 0;
  constexpr std::size_t kChunk = 1u << 30;
  while (input_offset < data.size()) {
    const std::size_t chunk = std::min(kChunk, data.size() - input_offset);
    int written = 0;
    const int ret =
        encrypt
            ? EVP_EncryptUpdate(
                  ctx.get(),
                  reinterpret_cast<unsigned char *>(output.data() +
                                                   output_offset),
                  &written,
                  reinterpret_cast<const unsigned char *>(data.data() +
                                                         input_offset),
                  static_cast<int>(chunk))
            : EVP_DecryptUpdate(
                  ctx.get(),
                  reinterpret_cast<unsigned char *>(output.data() +
                                                   output_offset),
                  &written,
                  reinterpret_cast<const unsigned char *>(data.data() +
                                                         input_offset),
                  static_cast<int>(chunk));
    if (ret != 1) {
      ERR_clear_error();
      return encrypt ? internal_error(view, "AES 加密失败")
                     : invalid_input(view, "AES 解密失败");
    }
    input_offset += chunk;
    output_offset += static_cast<std::size_t>(written);
  }
  int final_written = 0;
  const int final_ret =
      encrypt
          ? EVP_EncryptFinal_ex(
                ctx.get(),
                reinterpret_cast<unsigned char *>(output.data() +
                                                 output_offset),
                &final_written)
          : EVP_DecryptFinal_ex(
                ctx.get(),
                reinterpret_cast<unsigned char *>(output.data() +
                                                 output_offset),
                &final_written);
  if (final_ret != 1) {
    ERR_clear_error();
    return encrypt ? internal_error(view, "AES 加密失败")
                   : invalid_input(view, "AES 解密失败：padding 不合法");
  }
  output_offset += static_cast<std::size_t>(final_written);
  output.resize(output_offset);
  return ok_string(view, output);
}

std::string hex_encode_bytes(const unsigned char *data, std::size_t size) {
  static const char kDigits[] = "0123456789abcdef";
  std::string out;
  out.resize(size * 2);
  for (std::size_t i = 0; i < size; ++i) {
    out[i * 2] = kDigits[data[i] >> 4];
    out[i * 2 + 1] = kDigits[data[i] & 0x0F];
  }
  return out;
}

constexpr char kBase64Alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64_encode_bytes(const std::string &data) {
  std::string out;
  out.reserve(((data.size() + 2) / 3) * 4);
  const auto byte_at = [&data](std::size_t i) -> unsigned int {
    return static_cast<unsigned char>(data[i]);
  };
  for (std::size_t i = 0; i < data.size(); i += 3) {
    const unsigned int a = byte_at(i);
    const bool has_b = i + 1 < data.size();
    const bool has_c = i + 2 < data.size();
    const unsigned int b = has_b ? byte_at(i + 1) : 0;
    const unsigned int c = has_c ? byte_at(i + 2) : 0;
    const unsigned int triple = (a << 16) | (b << 8) | c;
    out.push_back(kBase64Alphabet[(triple >> 18) & 0x3F]);
    out.push_back(kBase64Alphabet[(triple >> 12) & 0x3F]);
    out.push_back(has_b ? kBase64Alphabet[(triple >> 6) & 0x3F] : '=');
    out.push_back(has_c ? kBase64Alphabet[triple & 0x3F] : '=');
  }
  return out;
}

int base64_value(unsigned char c) {
  if (c >= 'A' && c <= 'Z') {
    return c - 'A';
  }
  if (c >= 'a' && c <= 'z') {
    return c - 'a' + 26;
  }
  if (c >= '0' && c <= '9') {
    return c - '0' + 52;
  }
  if (c == '+') {
    return 62;
  }
  if (c == '/') {
    return 63;
  }
  return -1;
}

bool base64_decode_text(const std::string &text, std::string &out) {
  out.clear();
  if (text.empty()) {
    return true;
  }
  const std::size_t len = text.size();
  if (len % 4 == 1) {
    return false;
  }
  std::size_t padding = 0;
  if (text.back() == '=') {
    padding = 1;
    if (len >= 2 && text[len - 2] == '=') {
      padding = 2;
    }
  }
  if (padding > 0 && len % 4 != 0) {
    return false;
  }
  const std::size_t data_len = len - padding;
  out.reserve((data_len * 3) / 4);
  std::uint32_t accumulator = 0;
  int bits = 0;
  for (std::size_t i = 0; i < len; ++i) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if (i >= data_len) {
      if (c != '=') {
        out.clear();
        return false;
      }
      continue;
    }
    if (c == '=') {
      out.clear();
      return false;
    }
    const int value = base64_value(c);
    if (value < 0) {
      out.clear();
      return false;
    }
    accumulator = (accumulator << 6) | static_cast<unsigned int>(value);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<char>((accumulator >> bits) & 0xFF));
    }
  }
  if (bits > 0) {
    const std::uint32_t mask = (1u << bits) - 1u;
    if ((accumulator & mask) != 0) {
      out.clear();
      return false;
    }
  }
  return true;
}

int hex_digit(unsigned char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;
using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;

} // namespace

struct CryptoModule::Impl {
  std::mutex mutex;
  std::unordered_set<std::string> installed;
};

CryptoModule::CryptoModule() : impl_(std::make_unique<Impl>()) {}

CryptoModule::~CryptoModule() = default;

Status CryptoModule::install(const PluginModuleContext &ctx) {
  sol::table host = ctx.host_table;
  if (!host.valid() || ctx.lua.lua_state() == nullptr) {
    return Status::failure(
        Error::make(ErrorCode::Internal, "无效的插件模块上下文"));
  }
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->installed.insert(ctx.plugin_id).second) {
      return Status::failure(
          Error::make(ErrorCode::Internal, "该插件已安装 host.crypto"));
    }
  }

  sol::state_view lua = ctx.lua;
  sol::table crypto = lua.create_table();

  crypto["aes_cbc_encrypt"] =
      [](sol::this_state ts,
         sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    expect_count(args, 3, "aes_cbc_encrypt");
    const std::string key = expect_string(args, 0, "key");
    const std::string iv = expect_string(args, 1, "iv");
    const std::string data = expect_string(args, 2, "data");
    return aes_crypt(view, key, &iv, data, /*encrypt=*/true, /*cbc=*/true);
  };
  crypto["aes_cbc_decrypt"] =
      [](sol::this_state ts,
         sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    expect_count(args, 3, "aes_cbc_decrypt");
    const std::string key = expect_string(args, 0, "key");
    const std::string iv = expect_string(args, 1, "iv");
    const std::string data = expect_string(args, 2, "data");
    return aes_crypt(view, key, &iv, data, /*encrypt=*/false, /*cbc=*/true);
  };
  crypto["aes_ecb_encrypt"] =
      [](sol::this_state ts,
         sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    expect_count(args, 2, "aes_ecb_encrypt");
    const std::string key = expect_string(args, 0, "key");
    const std::string data = expect_string(args, 1, "data");
    return aes_crypt(view, key, nullptr, data, /*encrypt=*/true, /*cbc=*/false);
  };
  crypto["aes_ecb_decrypt"] =
      [](sol::this_state ts,
         sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    expect_count(args, 2, "aes_ecb_decrypt");
    const std::string key = expect_string(args, 0, "key");
    const std::string data = expect_string(args, 1, "data");
    return aes_crypt(view, key, nullptr, data, /*encrypt=*/false,
                     /*cbc=*/false);
  };

  crypto["rsa_encrypt_public"] =
      [](sol::this_state ts,
         sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    expect_count(args, 2, "rsa_encrypt_public");
    const std::string pem = expect_string(args, 0, "pem");
    const std::string data = expect_string(args, 1, "data");
    if (pem.empty() ||
        pem.size() > static_cast<std::size_t>(
                         std::numeric_limits<int>::max())) {
      return invalid_input(view, "PEM 公钥无效");
    }

    ERR_clear_error();
    BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())),
               BIO_free);
    if (!bio) {
      return internal_error(view, "无法读取 PEM 公钥");
    }
    // OpenSSL 3 解码器同时支持 SubjectPublicKeyInfo 与 PKCS#1 公钥 PEM。
    EVP_PKEY *raw_pkey = nullptr;
    OSSL_DECODER_CTX *decoder = OSSL_DECODER_CTX_new_for_pkey(
        &raw_pkey, "PEM", nullptr, "RSA", EVP_PKEY_PUBLIC_KEY, nullptr,
        nullptr);
    const bool decoded =
        decoder != nullptr && OSSL_DECODER_from_bio(decoder, bio.get()) == 1;
    OSSL_DECODER_CTX_free(decoder);
    PkeyPtr pkey(raw_pkey, EVP_PKEY_free);
    if (!decoded || !pkey) {
      ERR_clear_error();
      return invalid_input(view, "PEM 公钥无效");
    }
    if (EVP_PKEY_get_base_id(pkey.get()) != EVP_PKEY_RSA) {
      ERR_clear_error();
      return invalid_input(view, "PEM 不是 RSA 公钥");
    }
    const int key_size = EVP_PKEY_get_size(pkey.get());
    if (key_size <= 0) {
      ERR_clear_error();
      return internal_error(view, "无法获取 RSA 公钥长度");
    }
    if (key_size <= 11 ||
        data.size() > static_cast<std::size_t>(key_size - 11)) {
      ERR_clear_error();
      return invalid_input(view, "RSA 明文过长");
    }
    PkeyCtxPtr ctx(EVP_PKEY_CTX_new(pkey.get(), nullptr), EVP_PKEY_CTX_free);
    if (!ctx) {
      ERR_clear_error();
      return internal_error(view, "无法创建 RSA 上下文");
    }
    if (EVP_PKEY_encrypt_init(ctx.get()) != 1 ||
        EVP_PKEY_CTX_set_rsa_padding(ctx.get(), RSA_PKCS1_PADDING) != 1) {
      ERR_clear_error();
      return internal_error(view, "初始化 RSA 加密失败");
    }
    std::size_t out_length = 0;
    if (EVP_PKEY_encrypt(
            ctx.get(), nullptr, &out_length,
            reinterpret_cast<const unsigned char *>(data.data()),
            data.size()) != 1) {
      ERR_clear_error();
      return internal_error(view, "RSA 加密失败");
    }
    std::string output(out_length, '\0');
    if (EVP_PKEY_encrypt(
            ctx.get(), reinterpret_cast<unsigned char *>(output.data()),
            &out_length,
            reinterpret_cast<const unsigned char *>(data.data()),
            data.size()) != 1) {
      ERR_clear_error();
      return internal_error(view, "RSA 加密失败");
    }
    output.resize(out_length);
    return ok_string(view, output);
  };

  crypto["md5"] = [](sol::this_state ts,
                     sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    expect_count(args, 1, "md5");
    const std::string data = expect_string(args, 0, "data");
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_length = 0;
    ERR_clear_error();
    if (EVP_Digest(data.data(), data.size(), digest, &digest_length, EVP_md5(),
                   nullptr) != 1) {
      ERR_clear_error();
      return internal_error(view, "MD5 计算失败");
    }
    return ok_string(view, hex_encode_bytes(digest, digest_length));
  };

  crypto["base64_encode"] =
      [](sol::this_state ts,
         sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    expect_count(args, 1, "base64_encode");
    const std::string data = expect_string(args, 0, "data");
    return ok_string(view, base64_encode_bytes(data));
  };

  crypto["base64_decode"] =
      [](sol::this_state ts,
         sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    expect_count(args, 1, "base64_decode");
    const std::string text = expect_string(args, 0, "text");
    std::string decoded;
    if (!base64_decode_text(text, decoded)) {
      return invalid_input(view, "base64 数据非法");
    }
    return ok_string(view, decoded);
  };

  crypto["hex_encode"] =
      [](sol::this_state ts,
         sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    expect_count(args, 1, "hex_encode");
    const std::string data = expect_string(args, 0, "data");
    return ok_string(
        view, hex_encode_bytes(
                  reinterpret_cast<const unsigned char *>(data.data()),
                  data.size()));
  };

  crypto["hex_decode"] =
      [](sol::this_state ts,
         sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    expect_count(args, 1, "hex_decode");
    const std::string text = expect_string(args, 0, "text");
    if (text.size() % 2 != 0) {
      return invalid_input(view, "hex 数据长度必须是偶数");
    }
    std::string output;
    output.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
      const int high = hex_digit(static_cast<unsigned char>(text[i]));
      const int low = hex_digit(static_cast<unsigned char>(text[i + 1]));
      if (high < 0 || low < 0) {
        return invalid_input(view, "hex 数据非法");
      }
      output.push_back(static_cast<char>((high << 4) | low));
    }
    return ok_string(view, output);
  };

  crypto["random_bytes"] =
      [](sol::this_state ts,
         sol::variadic_args args) -> sol::variadic_results {
    sol::state_view view = ts;
    expect_count(args, 1, "random_bytes");
    const lua_Integer count =
        expect_integer(view.lua_state(), args, 0, "n");
    if (count < 0 || static_cast<std::size_t>(count) > kMaxRandomBytes) {
      throw std::runtime_error("n 必须是 0 到 1048576 之间的整数");
    }
    if (count == 0) {
      return ok_string(view, std::string());
    }
    std::string bytes(static_cast<std::size_t>(count), '\0');
    ERR_clear_error();
    if (RAND_bytes(reinterpret_cast<unsigned char *>(bytes.data()),
                   static_cast<int>(count)) != 1) {
      ERR_clear_error();
      return internal_error(view, "随机数生成失败");
    }
    return ok_string(view, bytes);
  };

  host["crypto"] = crypto;
  return Status::success();
}

Status CryptoModule::commit(const PluginModuleContext &) {
  return Status::success();
}

void CryptoModule::discard(const PluginModuleContext &ctx) noexcept {
  try {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->installed.erase(ctx.plugin_id);
  } catch (...) {
  }
}

void CryptoModule::close() noexcept {
  try {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->installed.clear();
  } catch (...) {
  }
}

} // namespace musicd::plugin
