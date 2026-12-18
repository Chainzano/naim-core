#pragma once

#include <map>
#include <string>

namespace naim::controller {

// A request to the office of a plane. These are all the values of a caller
// that PlaneOfficeService reads. There is no field for headers.
struct PlaneOfficeRequest {
  std::string method;
  // The part of the path after /office.
  std::string path_suffix;
  // The service refuses a parameter that the office does not read.
  std::map<std::string, std::string> query;
  std::string body;
  // The checked principal of an approval decision (POST /approvals/<id>).
  // The service writes it into the body and replaces a value of the client,
  // so the office records only a checked principal.
  std::string decided_by;
};

}  // namespace naim::controller
