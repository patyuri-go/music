// host.crypto 扩展模块的单元测试。
//
// 使用真实 PluginHost 在临时插件树中运行 Lua 脚本，覆盖白名单函数集合、
// 已知向量、二进制输入输出、RSA 公钥加密往返与两类错误语义。

#include "plugin/crypto/crypto_module.h"
#include "plugin/plugin_host.h"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <gtest/gtest.h>
#include <sol/sol.hpp>

#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

namespace fs = std::filesystem;

using musicd::Status;
using musicd::plugin::CryptoModule;
using musicd::plugin::PluginHost;
using musicd::plugin::PluginHostModule;
using musicd::plugin::PluginHostOptions;
using musicd::plugin::PluginModuleContext;

class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_plugin_crypto_test_" + std::to_string(::getpid()) + "_" +
             std::to_string(counter.fetch_add(1)));
    std::error_code ec;
    fs::remove_all(path_, ec);
    fs::create_directories(path_, ec);
  }

  ~TempTree() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }

  TempTree(const TempTree &) = delete;
  TempTree &operator=(const TempTree &) = delete;

  const fs::path &path() const { return path_; }

  void write(const fs::path &relative, const std::string &content) const {
    const fs::path target = path_ / relative;
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) {
      throw std::runtime_error("无法写入测试文件: " + target.string());
    }
  }

  void add_plugin(const std::string &directory, const std::string &id,
                  const std::string &body) const {
    write(fs::path(directory) / "manifest.json",
          R"({"id": ")" + id + R"(", "entry": "main.lua"})");
    write(fs::path(directory) / "main.lua",
          "function setup(host, settings)\n" + body + "\nend\n");
  }

private:
  fs::path path_;
};

class CaptureModule final : public PluginHostModule {
public:
  Status install(const PluginModuleContext &ctx) override {
    sol::table host = ctx.host_table;
    if (!host.valid()) {
      return Status::failure(
          musicd::Error::make(musicd::ErrorCode::Internal, "无效的宿主表"));
    }
    host["capture"] = [this, id = ctx.plugin_id](const std::string &name,
                                                const std::string &value) {
      std::lock_guard<std::mutex> lock(mutex_);
      captured_[id + ":" + name] = value;
    };
    return Status::success();
  }
  Status commit(const PluginModuleContext &) override {
    return Status::success();
  }
  void discard(const PluginModuleContext &) noexcept override {}
  void close() noexcept override {}

  std::string get(const std::string &key) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = captured_.find(key);
    return it == captured_.end() ? std::string() : it->second;
  }

private:
  std::mutex mutex_;
  std::map<std::string, std::string> captured_;
};

std::string first_error(const musicd::plugin::LoadResult &result) {
  return result.errors.empty() ? std::string() : result.errors.front();
}

PluginHostOptions options_for(const TempTree &tree,
                              std::shared_ptr<CaptureModule> capture) {
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.fail_if_all_failed = false;
  options.modules.push_back(std::move(capture));
  options.modules.push_back(std::make_shared<CryptoModule>());
  return options;
}

constexpr const char *kPublicPem =
    "-----BEGIN PUBLIC KEY-----\n"
    "MIGfMA0GCSqGSIb3DQEBAQUAA4GNADCBiQKBgQCjlbgPadXAgnwBNhtjaMS4MyzV\n"
    "RPvk4NcEfbghueKv2uelmTW7gAKaC/ssAik8hLyH3Eh3ba8QtdxbPmPbfWRZVkSf\n"
    "Ei0a5oYNJSe6i5q1u7j2ghkjnvFv+lMP4LuwuibhjVN2eFBNLHYBQ9lA6fD2MwD0\n"
    "VoKqMnL+2tFXeeUxZQIDAQAB\n"
    "-----END PUBLIC KEY-----\n";

constexpr const char *kPkcs1PublicPem =
    "-----BEGIN RSA PUBLIC KEY-----\n"
    "MIGJAoGBAKOVuA9p1cCCfAE2G2NoxLgzLNVE++Tg1wR9uCG54q/a56WZNbuAApoL\n"
    "+ywCKTyEvIfcSHdtrxC13Fs+Y9t9ZFlWRJ8SLRrmhg0lJ7qLmrW7uPaCGSOe8W/6\n"
    "Uw/gu7C6JuGNU3Z4UE0sdgFD2UDp8PYzAPRWgqoycv7a0Vd55TFlAgMBAAE=\n"
    "-----END RSA PUBLIC KEY-----\n";

constexpr const char *kEcPublicPem =
    "-----BEGIN PUBLIC KEY-----\n"
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEota9/C1FGSSJPMCk9GvybKH4Qc7o\n"
    "gWPLYpkCvZZ3Y1lSMyqYXNc1Kl2urP/grrYGZnrSfPsXz9gUjZ/h9OK+Pw==\n"
    "-----END PUBLIC KEY-----\n";

constexpr const char *kPrivatePem =
    "-----BEGIN PRIVATE KEY-----\n"
    "MIICeAIBADANBgkqhkiG9w0BAQEFAASCAmIwggJeAgEAAoGBAKOVuA9p1cCCfAE2\n"
    "G2NoxLgzLNVE++Tg1wR9uCG54q/a56WZNbuAApoL+ywCKTyEvIfcSHdtrxC13Fs+\n"
    "Y9t9ZFlWRJ8SLRrmhg0lJ7qLmrW7uPaCGSOe8W/6Uw/gu7C6JuGNU3Z4UE0sdgFD\n"
    "2UDp8PYzAPRWgqoycv7a0Vd55TFlAgMBAAECgYEAnELpdrfHesRqRhH0aaprt/US\n"
    "j4r8/+6TFnQtTvItC4UVIIfQ3xHx6kslnC1YTLoTCciv5H1+7Hx8SSC47LLEBldM\n"
    "tCV6JVOD4WU4xrBtAVYlsU7zwgvg5lATDkNUcRw5zLeBKxshr/x4/1OVCh3S5OHp\n"
    "PIO4IPuRaZBzfB95FUECQQDWnipH0HhaUQBGda5KZKDmlBInJnsMqnC/YV5lwDNf\n"
    "q/HbBJaZ/BXKJu/vbrQn/QCjF19S0NKnTKB9y9d166CxAkEAwyB+id1l/b+xZIlL\n"
    "btg1kx5onqlkJbQePkmhp0QlVmlqAD/4gUp7wXyJeVUitylPFcYeR2GwiIK8fZNt\n"
    "gwTo9QJBALnmxzjtm1KgV1yxEwfdooIYQKEo8+1EteUQsnPwyI9WoWjV0J4Rfc5d\n"
    "a/g6LFN3E9YxqKBTwiSoe1x79WZvdAECQFv9BaqY5Wwq4sYys40eAKPKwieKU9wy\n"
    "fc9/huYEClYifAaCIfVR1+XvgB/jMuqGXvI05DFirIaum43X4tjRh8ECQQCa5+g7\n"
    "IqyrlZpi6x/6TcNRQLTNeS17nJdgh5szJgrdX5Gci8XWUa/I91TM480YtGXx2J1/\n"
    "xbDAl0z5QwyhEPsx\n"
    "-----END PRIVATE KEY-----\n";

std::string rsa_decrypt_pkcs1(const std::string &ciphertext) {
  BIO *bio = BIO_new_mem_buf(kPrivatePem, -1);
  if (!bio) {
    return {};
  }
  EVP_PKEY *pkey =
      PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
  BIO_free(bio);
  if (!pkey) {
    return {};
  }
  EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(pkey, nullptr);
  std::string plaintext;
  if (ctx && EVP_PKEY_decrypt_init(ctx) == 1 &&
      EVP_PKEY_CTX_set_rsa_padding(ctx, RSA_PKCS1_PADDING) == 1) {
    std::size_t out_len = 0;
    if (EVP_PKEY_decrypt(
            ctx, nullptr, &out_len,
            reinterpret_cast<const unsigned char *>(ciphertext.data()),
            ciphertext.size()) == 1) {
      plaintext.resize(out_len);
      if (EVP_PKEY_decrypt(
              ctx, reinterpret_cast<unsigned char *>(plaintext.data()),
              &out_len,
              reinterpret_cast<const unsigned char *>(ciphertext.data()),
              ciphertext.size()) == 1) {
        plaintext.resize(out_len);
      } else {
        plaintext.clear();
      }
    }
  }
  EVP_PKEY_CTX_free(ctx);
  EVP_PKEY_free(pkey);
  return plaintext;
}

TEST(PluginCryptoModuleTest, LuaApiKnownVectorsAndErrors) {
  TempTree tree;
  auto capture = std::make_shared<CaptureModule>();
  std::string script = R"LUA(
    local c = host.crypto
    local expected = {
      "aes_cbc_encrypt", "aes_cbc_decrypt",
      "aes_ecb_encrypt", "aes_ecb_decrypt",
      "rsa_encrypt_public", "md5",
      "base64_encode", "base64_decode",
      "hex_encode", "hex_decode", "random_bytes",
    }
    local seen = {}
    local count = 0
    for key, value in pairs(c) do
      count = count + 1
      assert(seen[key] == nil)
      seen[key] = value
      assert(type(value) == "function")
    end
    assert(count == #expected)
    for _, key in ipairs(expected) do
      assert(type(seen[key]) == "function")
      assert((c[key]) == seen[key])
    end

    local function expect_lua_error(fn)
      local ok = pcall(fn)
      assert(not ok, "expected Lua error")
    end
    local function expect_nil_code(fn, code)
      local value, err = fn()
      assert(value == nil, "expected nil result")
      assert(type(err) == "table", "expected error table")
      assert(err.code == code, "unexpected code: " .. tostring(err.code))
      assert(type(err.message) == "string" and #err.message > 0)
      assert(err.retryable == false)
    end

    -- md5 / hex / base64 已知向量与二进制往返。
    assert(c.md5("hello world") == "5eb63bbbe01eeed093cb22bb8f5acdc3")
    assert(c.md5("") == "d41d8cd98f00b204e9800998ecf8427e")
    assert(c.hex_encode("hello") == "68656c6c6f")
    assert(c.hex_decode("68656C6C6F") == "hello")
    assert(c.base64_encode("hello world") == "aGVsbG8gd29ybGQ=")
    assert(c.base64_decode("aGVsbG8gd29ybGQ=") == "hello world")
    local binary = "\0\255\1\2\128\0tail"
    assert(c.hex_decode(c.hex_encode(binary)) == binary)
    assert(c.base64_decode(c.base64_encode(binary)) == binary)
    assert(c.base64_decode("") == "")
    assert(c.hex_decode("") == "")

    -- 格式错误返回 nil + invalid_request。
    expect_nil_code(function() return c.base64_decode("*") end, "invalid_request")
    expect_nil_code(function() return c.base64_decode("abcde") end, "invalid_request")
    expect_nil_code(function() return c.base64_decode("a===") end, "invalid_request")
    expect_nil_code(function() return c.base64_decode("AB=C") end, "invalid_request")
    expect_nil_code(function() return c.base64_decode("ab==") end, "invalid_request")
    expect_nil_code(function() return c.hex_decode("abc") end, "invalid_request")
    expect_nil_code(function() return c.hex_decode("zz") end, "invalid_request")

    -- AES 参数错误抛 Lua error，密文格式/padding 错误返回 invalid_request。
    local k128 = c.hex_decode("000102030405060708090a0b0c0d0e0f")
    local k192 = c.hex_decode(
      "000102030405060708090a0b0c0d0e0f1011121314151617")
    local k256 = c.hex_decode(
      "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f")
    local iv = c.hex_decode("101112131415161718191a1b1c1d1e1f")
    local plain = "hello world"

    local c128 = c.aes_cbc_encrypt(k128, iv, plain)
    assert(c.hex_encode(c128) == "cda122e671f0f91095f426334e422b2b")
    assert(c.aes_cbc_decrypt(k128, iv, c128) == plain)
    local c192 = c.aes_cbc_encrypt(k192, iv, plain)
    assert(c.hex_encode(c192) == "c6583d74a90c9bf9537bbdb35e9dfb2e")
    assert(c.aes_cbc_decrypt(k192, iv, c192) == plain)
    local c256 = c.aes_cbc_encrypt(k256, iv, plain)
    assert(c.hex_encode(c256) == "eddf7dbf09859850e23890f192a44f93")
    assert(c.aes_cbc_decrypt(k256, iv, c256) == plain)

    local e128 = c.aes_ecb_encrypt(k128, plain)
    assert(c.hex_encode(e128) == "9276fdf384f38518fa6c8310f191678d")
    assert(c.aes_ecb_decrypt(k128, e128) == plain)
    local e192 = c.aes_ecb_encrypt(k192, plain)
    assert(c.hex_encode(e192) == "9de19f69673dcf74f2891ccecceb7c34")
    assert(c.aes_ecb_decrypt(k192, e192) == plain)
    local e256 = c.aes_ecb_encrypt(k256, plain)
    assert(c.hex_encode(e256) == "af79df073287ee3f511d2556d54dce39")
    assert(c.aes_ecb_decrypt(k256, e256) == plain)

    local empty_c = c.aes_cbc_encrypt(k128, iv, "")
    assert(c.hex_encode(empty_c) == "0a940bb5416ef045f1c39458c653ea5a")
    assert(c.aes_cbc_decrypt(k128, iv, empty_c) == "")
    assert(c.aes_ecb_decrypt(k128, c.aes_ecb_encrypt(k128, binary)) == binary)
    assert(c.aes_cbc_decrypt(k256, iv, c.aes_cbc_encrypt(k256, iv, binary)) == binary)

    expect_nil_code(function() return c.aes_cbc_decrypt(k128, iv, "") end, "invalid_request")
    expect_nil_code(function() return c.aes_cbc_decrypt(k128, iv, "\1\2\3") end, "invalid_request")
    expect_nil_code(function() return c.aes_ecb_decrypt(k128, "x") end, "invalid_request")
    local tampered = c.aes_cbc_encrypt(k128, iv, "hello")
    tampered = tampered:sub(1, #tampered - 1) .. "\0"
    expect_nil_code(function() return c.aes_cbc_decrypt(k128, iv, tampered) end, "invalid_request")

    expect_lua_error(function() c.aes_cbc_encrypt("short", iv, plain) end)
    expect_lua_error(function() c.aes_cbc_encrypt(k128, "short", plain) end)
    expect_lua_error(function() c.aes_cbc_decrypt(k128, iv, 123) end)
    expect_lua_error(function() c.aes_ecb_encrypt(k256, plain, "extra") end)
    expect_lua_error(function() c.md5() end)
    expect_lua_error(function() c.md5(12) end)
    expect_lua_error(function() c.base64_encode(nil) end)

    -- random_bytes 边界和类型。
    assert(c.random_bytes(0) == "")
    local r1 = c.random_bytes(32)
    local r2 = c.random_bytes(32)
    assert(#r1 == 32 and #r2 == 32 and r1 ~= r2)
    assert(#c.random_bytes(1048576) == 1048576)
    expect_lua_error(function() c.random_bytes(-1) end)
    expect_lua_error(function() c.random_bytes(1048577) end)
    expect_lua_error(function() c.random_bytes(1.5) end)
    expect_lua_error(function() c.random_bytes("32") end)

    -- 捕获 RSA 密文交给 C++ 用私钥解密。
    host.capture("spki", c.rsa_encrypt_public([=[__SPKI__]=], plain))
    host.capture("pkcs1", c.rsa_encrypt_public([=[__PKCS1__]=], plain))
    host.capture("max", c.rsa_encrypt_public([=[__SPKI__]=], string.rep("A", 117)))
    host.capture("empty", c.rsa_encrypt_public([=[__SPKI__]=], ""))

    expect_nil_code(function()
      return c.rsa_encrypt_public([=[__SPKI__]=], string.rep("A", 118))
    end, "invalid_request")
    expect_nil_code(function()
      return c.rsa_encrypt_public([=[__EC__]=], plain)
    end, "invalid_request")
    expect_nil_code(function()
      return c.rsa_encrypt_public("not a pem", plain)
    end, "invalid_request")
    expect_nil_code(function()
      return c.rsa_encrypt_public([=[__PRIV__]=], plain)
    end, "invalid_request")
    expect_nil_code(function()
      return c.rsa_encrypt_public("", plain)
    end, "invalid_request")
    expect_lua_error(function() c.rsa_encrypt_public("pem") end)
    expect_lua_error(function() c.rsa_encrypt_public("pem", 123) end)
  )LUA";

  const auto replace_all = [](std::string &text, const std::string &from,
                              const std::string &to) {
    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
      text.replace(pos, from.size(), to);
      pos += to.size();
    }
  };
  replace_all(script, "__SPKI__", kPublicPem);
  replace_all(script, "__PKCS1__", kPkcs1PublicPem);
  replace_all(script, "__EC__", kEcPublicPem);
  replace_all(script, "__PRIV__", kPrivatePem);
  tree.add_plugin("crypto", "crypto-ok", script);

  PluginHost host(options_for(tree, capture));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  ASSERT_EQ(result.value().plugins.size(), 1u);

  const std::string spki = capture->get("crypto-ok:spki");
  const std::string pkcs1 = capture->get("crypto-ok:pkcs1");
  const std::string max_plain = capture->get("crypto-ok:max");
  const std::string empty_plain = capture->get("crypto-ok:empty");
  EXPECT_EQ(spki.size(), 128u);
  EXPECT_EQ(pkcs1.size(), 128u);
  EXPECT_EQ(rsa_decrypt_pkcs1(spki), "hello world");
  EXPECT_EQ(rsa_decrypt_pkcs1(pkcs1), "hello world");
  EXPECT_EQ(rsa_decrypt_pkcs1(max_plain), std::string(117, 'A'));
  EXPECT_EQ(rsa_decrypt_pkcs1(empty_plain), "");
  host.close();
}

TEST(PluginCryptoModuleTest, MultiplePluginsReceiveCryptoApi) {
  TempTree tree;
  auto crypto = std::make_shared<CryptoModule>();
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.fail_if_all_failed = false;
  options.modules.push_back(crypto);
  tree.add_plugin("one", "crypto-one", R"LUA(
    assert(type(host.crypto) == "table")
    assert(host.crypto.md5("") ==
      "d41d8cd98f00b204e9800998ecf8427e")
  )LUA");
  tree.add_plugin("two", "crypto-two", R"LUA(
    assert(type(host.crypto) == "table")
    assert(host.crypto.hex_encode("A") == "41")
  )LUA");
  PluginHost host(std::move(options));
  auto result = host.load_all();
  ASSERT_TRUE(result.ok());
  ASSERT_EQ(result.value().plugins.size(), 2u);
  ASSERT_TRUE(result.value().errors.empty()) << first_error(result.value());
  host.close();
}

} // namespace
