#ifndef IO_FILE_STREAM_H
#define IO_FILE_STREAM_H

#include "io/byte_io.h"

#include <memory>
#include <string>

namespace musicd::io {

// 本地文件流。打不开返回 ErrorCode::NotFound。
Result<std::unique_ptr<IByteReader>>
make_file_stream(std::string path, std::string mime_type);

} // namespace musicd::io

#endif // IO_FILE_STREAM_H