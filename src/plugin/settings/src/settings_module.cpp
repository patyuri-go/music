#include "plugin/settings/settings_module.h"

#include "core/json_util.h"
#include "plugin/json_convert.h"

#include <sol/sol.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>

namespace musicd::plugin {
namespace {

constexpr const char *kSettingsFileName = "settings.json";
constexpr const char *kTempFileName = "settings.json.tmp";

sol::variadic_results reject_view(sol::state_view view, const char *code,
                                  const std::string &message) {
  sol::variadic_results out;
  out.push_back(sol::object(view.lua_state(), sol::lua_nil));
  sol::table error = view.create_table(0, 3);
  error["code"] = std::string(code);
  error["message"] = message;
  error["retryable"] = false;
  out.push_back(error);
  return out;
}

// 写同目录临时文件后 rename 原子替换；失败时清理临时文件。
bool write_atomic(const std::filesystem::path &path, const std::string &text,
                  std::string &error) {
  const std::filesystem::path temp = path.parent_path() / kTempFileName;
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
      error = "无法打开临时配置文件: " + temp.string();
      return false;
    }
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
    if (!out) {
      out.close();
      std::error_code ignore;
      std::filesystem::remove(temp, ignore);
      error = "写入临时配置文件失败: " + temp.string();
      return false;
    }
  }
  std::error_code ec;
  std::filesystem::rename(temp, path, ec);
  if (ec) {
    std::error_code ignore;
    std::filesystem::remove(temp, ignore);
    error = "替换配置文件失败: " + path.string() + ": " + ec.message();
    return false;
  }
  return true;
}

} // namespace

struct SettingsModule::Impl {
  struct PluginState {
    std::mutex mutex;
    std::filesystem::path path;
    Json::Value settings;
    bool closed = false;
  };

  std::mutex mutex;
  std::map<std::string, std::shared_ptr<PluginState>> states;

  Status install(const PluginModuleContext &ctx) {
    sol::table host = ctx.host_table;
    sol::state_view lua = ctx.lua;
    if (!host.valid() || lua.lua_state() == nullptr) {
      return Status::failure(
          Error::make(ErrorCode::Internal, "无效的插件模块上下文"));
    }
    auto state = std::make_shared<PluginState>();
    state->path = ctx.directory / kSettingsFileName;
    state->settings = ctx.settings;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (states.count(ctx.plugin_id) != 0) {
        return Status::failure(
            Error::make(ErrorCode::Internal, "该插件已安装 host.settings"));
      }
      states.emplace(ctx.plugin_id, state);
    }

    sol::table settings = lua.create_table();
    settings["read"] = [state](sol::this_state ts) -> sol::variadic_results {
      sol::state_view view = ts;
      Json::Value copy;
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed) {
          return reject_view(view, "internal", "插件已关闭");
        }
        copy = state->settings;
      }
      std::string error;
      sol::object value =
          json_convert::json_to_lua(view, copy, 0, error);
      if (!error.empty()) {
        return reject_view(view, "internal", error);
      }
      sol::variadic_results out;
      out.push_back(std::move(value));
      return out;
    };
    settings["write"] = [state](sol::this_state ts, sol::variadic_args args)
        -> sol::variadic_results {
      sol::state_view view = ts;
      if (args.size() < 1) {
        return reject_view(view, "invalid_request", "write 需要一个参数");
      }
      Json::Value value;
      std::unordered_set<const void *> seen;
      std::string error;
      if (!json_convert::lua_to_json(args[0], value, 0, seen, error)) {
        return reject_view(view, "invalid_request", error);
      }
      const std::string text = json_util::dump(value);
      if (text.size() > kMaxSettingsBytes) {
        return reject_view(view, "invalid_request",
                           "配置超过 1 MiB 限制");
      }
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->closed) {
          return reject_view(view, "internal", "插件已关闭");
        }
        std::string io_error;
        if (!write_atomic(state->path, text, io_error)) {
          return reject_view(view, "internal", io_error);
        }
        state->settings = std::move(value);
      }
      sol::variadic_results out;
      out.push_back(sol::make_object(view.lua_state(), true));
      return out;
    };
    host["settings"] = settings;
    return Status::success();
  }

  void discard(const PluginModuleContext &ctx) noexcept {
    try {
      std::shared_ptr<PluginState> state;
      {
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = states.find(ctx.plugin_id);
        if (it == states.end()) {
          return;
        }
        state = std::move(it->second);
        states.erase(it);
      }
      std::lock_guard<std::mutex> lock(state->mutex);
      state->closed = true;
    } catch (...) {
    }
  }

  void close() noexcept {
    try {
      std::map<std::string, std::shared_ptr<PluginState>> drained;
      {
        std::lock_guard<std::mutex> lock(mutex);
        drained.swap(states);
      }
      for (auto &entry : drained) {
        std::lock_guard<std::mutex> lock(entry.second->mutex);
        entry.second->closed = true;
      }
    } catch (...) {
    }
  }
};

SettingsModule::SettingsModule() : impl_(std::make_unique<Impl>()) {}

SettingsModule::~SettingsModule() { close(); }

Status SettingsModule::install(const PluginModuleContext &ctx) {
  return impl_->install(ctx);
}

Status SettingsModule::commit(const PluginModuleContext &ctx) {
  (void)ctx;
  return Status::success();
}

void SettingsModule::discard(const PluginModuleContext &ctx) noexcept {
  impl_->discard(ctx);
}

void SettingsModule::close() noexcept { impl_->close(); }

} // namespace musicd::plugin
