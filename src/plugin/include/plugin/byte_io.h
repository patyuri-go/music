#ifndef PLUGIN_BYTE_IO_H
#define PLUGIN_BYTE_IO_H

#include "core/error.h"
#include "io/byte_io.h"
#include "plugin/plugin_host.h"

#include <sol/sol.hpp>

#include <functional>
#include <memory>

namespace musicd::io {
class IByteReader;
class IByteWriter;
} // namespace musicd::io

namespace musicd::plugin {

// 字节句柄执行阻塞操作时使用的调度器。空回调表示在调用线程立即执行
// （内存对象）；非空回调把任务投递到模块自己的线程池，返回 false 表示
// 当前无法接受更多任务。
using ByteIoSubmit = std::function<bool(std::function<void()>)>;

// 把底层 IByteReader/IByteWriter 包装成 Lua 原生句柄。包装层不改变底层
// 对象能力：IStreamMetadata/ISeekableReader 等能力通过底层对象直接转接，
// 供 take_byte_reader/writer 移交 C++ 后继续使用。
sol::object wrap_byte_reader(sol::state_view view,
                             std::shared_ptr<PluginExecutor> executor,
                             std::unique_ptr<io::IByteReader> reader,
                             ByteIoSubmit submit = {});
sol::object wrap_byte_writer(sol::state_view view,
                             std::shared_ptr<PluginExecutor> executor,
                             std::unique_ptr<io::IByteWriter> writer,
                             ByteIoSubmit submit = {});

// 把 Lua 字节句柄的底层对象所有权移交给 C++。必须在 runner 线程调用。
// 句柄无效/已转移返回 InvalidRequest；句柄仍有未完成读写操作返回 Conflict。
Result<std::unique_ptr<io::IByteReader>>
take_byte_reader(const sol::object &handle);
Result<std::unique_ptr<io::IByteWriter>>
take_byte_writer(const sol::object &handle);

// 由插件核心注入 host.bytes；cleanup_byte_io 在插件关闭时中止所有尚未
// 转移给 C++ 的存活 reader。
void inject_byte_io(sol::state_view view,
                    std::shared_ptr<PluginExecutor> executor, sol::table host);
void cleanup_byte_io(sol::state_view view) noexcept;

} // namespace musicd::plugin

#endif // PLUGIN_BYTE_IO_H
