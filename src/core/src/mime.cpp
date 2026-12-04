#include "core/mime.h"

namespace musicd {

std::string mimeType(const std::filesystem::path &path) {
  const std::string ext = path.extension().string();
  if (ext == ".mp3")
    return "audio/mpeg";
  if (ext == ".flac")
    return "audio/flac";
  if (ext == ".ogg")
    return "audio/ogg";
  if (ext == ".m4a")
    return "audio/mp4";
  if (ext == ".opus")
    return "audio/opus";
  if (ext == ".wav")
    return "audio/wav";
  if (ext == ".aac")
    return "audio/aac";
  if (ext == ".wma")
    return "audio/x-ms-wma";
  if (ext == ".jpg" || ext == ".jpeg")
    return "image/jpeg";
  if (ext == ".png")
    return "image/png";
  if (ext == ".webp")
    return "image/webp";
  if (ext == ".html" || ext == ".htm")
    return "text/html";
  if (ext == ".css")
    return "text/css";
  if (ext == ".js" || ext == ".mjs")
    return "application/javascript";
  if (ext == ".json")
    return "application/json";
  if (ext == ".svg")
    return "image/svg+xml";
  if (ext == ".woff2")
    return "font/woff2";
  if (ext == ".woff")
    return "font/woff";
  if (ext == ".ttf")
    return "font/ttf";
  if (ext == ".ico")
    return "image/x-icon";
  return "application/octet-stream";
}

} // namespace musicd
