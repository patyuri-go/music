#include "protocol/jellyfin/problem.h"

#include "core/json_util.h"
#include "http/util.h"

#include <json/json.h>

namespace jellyfin {

http_server::ResponsePtr problem_response(int status, const std::string &title,
                                          const std::string &detail) {
  Json::Value problem;
  problem["type"] = "about:blank";
  problem["title"] = title;
  problem["status"] = status;
  if (!detail.empty()) {
    problem["detail"] = detail;
  }
  return http_util::jsonResponse(status, json_util::dump(problem));
}

http_server::ResponsePtr problem_response_with_instance(
    int status, const std::string &title, const std::string &detail,
    const std::string &instance) {
  Json::Value problem;
  problem["type"] = "about:blank";
  problem["title"] = title;
  problem["status"] = status;
  problem["detail"] = detail;
  if (!instance.empty()) {
    problem["instance"] = "library://" + instance;
  }
  return http_util::jsonResponse(status, json_util::dump(problem));
}

} // namespace jellyfin
