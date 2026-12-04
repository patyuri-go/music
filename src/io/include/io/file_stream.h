#ifndef IO_FILE_STREAM_H
#define IO_FILE_STREAM_H

#include "io/byte_stream.h"

#include <memory>
#include <string>

namespace media_library {

// 本地文件流。打不开返回 ErrorCode::NotFound。
Result<std::unique_ptr<ByteStream>> make_file_stream(std::string path,
                                                     std::string mime_type);

} // namespace media_library

#endif // IO_FILE_STREAM_H
