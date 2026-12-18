#ifndef NET_COOKIE_JAR_H
#define NET_COOKIE_JAR_H

#include <memory>
#include <string>
#include <vector>

namespace http_client {

// 每个实例是一份独立的、纯内存的 cookie 状态，所有方法线程安全。
// 内存操作只在短 mutex 内完成；网络请求不持有该锁，因此同一个 jar
// 上的并发请求不会被宿主串行化。
class CookieJar final {
public:
  CookieJar();
  ~CookieJar();

  CookieJar(const CookieJar &) = delete;
  CookieJar &operator=(const CookieJar &) = delete;
  CookieJar(CookieJar &&) = delete;
  CookieJar &operator=(CookieJar &&) = delete;

  // 清空全部 cookie。
  void clear() noexcept;

  // 以 Netscape cookie 行数组导出/导入（可无损往返）。
  bool dump(std::vector<std::string> &lines, std::string &error) const;
  bool load(const std::vector<std::string> &lines, std::string &error);

  // 按 URL 写入一条或多条 Set-Cookie 风格字符串（可含换行分隔的多条）。
  bool set_cookie(const std::string &url, const std::string &header,
                  std::string &error);

  // 自动吸收响应里的 Set-Cookie 头；格式不合法的行直接忽略。
  void absorb(const std::string &url,
              const std::vector<std::string> &headers) noexcept;

  // 计算对某 URL 会发送的 Cookie 请求头值（无匹配时为空字符串）。
  bool cookie_header(const std::string &url, std::string &header,
                     std::string &error) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace http_client

#endif // NET_COOKIE_JAR_H
