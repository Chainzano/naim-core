#include "naim/state/plane_service_name.h"

#include <algorithm>

namespace naim {

bool PlaneServiceName::IsValid(std::string_view name) {
  return !name.empty() && name.size() <= 63 && std::ranges::all_of(name, [](char item) {
    return (item >= 'a' && item <= 'z') || (item >= '0' && item <= '9') || item == '-';
  });
}

}  // namespace naim
