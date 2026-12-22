#ifndef PLUGIN_WEB_WEB_TEST_SUPPORT_H
#define PLUGIN_WEB_WEB_TEST_SUPPORT_H

// Web 插件模块测试的共享设施：临时插件树、PluginHost 装配与通用测试插件源码。

#include "core/json_util.h"
#include "plugin/plugin_host.h"
#include "plugin/web/web_module.h"

#include <json/json.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

#include <utility>

namespace musicd::plugin::web_test {

namespace fs = std::filesystem;

class TempTree {
public:
  TempTree() {
    static std::atomic<int> counter{0};
    path_ = fs::temp_directory_path() /
            ("musicd_plugin_web_test_" + std::to_string(::getpid()) + "_" +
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

inline PluginHostOptions options_for(const TempTree &tree,
                                     const std::shared_ptr<WebModule> &web) {
  PluginHostOptions options;
  options.plugins_dir = tree.path();
  options.fail_if_all_failed = false;
  options.modules.push_back(web);
  return options;
}

struct LoadedFixture {
  std::shared_ptr<WebModule> web;
  std::unique_ptr<PluginHost> host;
};

inline LoadedFixture
load_plugin(const TempTree &tree, const std::string &body,
            WebModule::Options options = WebModule::Options{}) {
  LoadedFixture fixture;
  fixture.web = std::make_shared<WebModule>(options);
  tree.add_plugin("demo", "demo-id", body);
  fixture.host = std::make_unique<PluginHost>(options_for(tree, fixture.web));
  return fixture;
}

// 进程内调用 handle_http，等待响应；超时返回 nullopt。
inline std::optional<WebModule::HttpResponse>
send(WebModule &web, std::string method, std::string path,
     std::string body = {}) {
  auto promise = std::make_shared<std::promise<WebModule::HttpResponse>>();
  auto future = promise->get_future();
  WebModule::HttpRequest request;
  request.method = std::move(method);
  request.path = std::move(path);
  request.body = std::move(body);
  web.handle_http(std::move(request),
                  [promise](WebModule::HttpResponse response) {
                    promise->set_value(std::move(response));
                  });
  if (future.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
    return std::nullopt;
  }
  return future.get();
}

// 解析响应体 JSON；非法 JSON 返回 nullopt。
inline std::optional<Json::Value> parse_body(const WebModule::HttpResponse &response) {
  return json_util::parse(response.body);
}

// 注册静态目录 web/ 与若干 action：/echo、/fail、/boom、/unserializable。
inline const char *kEchoPlugin = R"(
    if type(host.register_static) ~= "function" then
      return false, "missing host.register_static"
    end
    if type(host.register_action) ~= "function" then
      return false, "missing host.register_action"
    end
    local ok, err = host.register_static({ dir = "web" })
    if not ok then return false, "static: " .. tostring(err and err.message) end
    local ok2, err2 = host.register_action({
      path = "/echo",
      handler = function(input, ctx)
        if type(ctx.cancelled) ~= "function" then return nil, { code = "internal", message = "no ctx.cancelled" } end
        return { echo = input, cancelled = ctx.cancelled(), deadline = ctx.deadline_ms }
      end,
    })
    if not ok2 then return false, "echo: " .. tostring(err2 and err2.message) end
    local ok3, err3 = host.register_action({
      path = "/fail",
      handler = function(input, ctx) return nil, { code = "not_found", message = "nope" } end,
    })
    if not ok3 then return false, "fail: " .. tostring(err3 and err3.message) end
    local ok4, err4 = host.register_action({
      path = "/boom",
      handler = function(input, ctx) error("boom") end,
    })
    if not ok4 then return false, "boom: " .. tostring(err4 and err4.message) end
    local ok5, err5 = host.register_action({
      path = "/unserializable",
      handler = function(input, ctx) return function() end end,
    })
    if not ok5 then return false, "unserializable: " .. tostring(err5 and err5.message) end
  )";

} // namespace musicd::plugin::web_test

#endif // PLUGIN_WEB_WEB_TEST_SUPPORT_H
