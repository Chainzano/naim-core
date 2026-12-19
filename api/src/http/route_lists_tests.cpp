// Each name in a route list of a handler is in the route table.
//
// A list is built at the first request of its handler. This test reads the
// lists in the source files, so a wrong name fails without a request.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>

#include "naim/operations/route_table.h"

namespace {

// The lists of one file. Adds the number of their names to `names`.
int CheckFile(const std::string& file, const std::string& text, int* names) {
  // Each entry starts with a name in quotes. `[^"]` finds a wrong name too.
  static const std::regex entry_pattern(R"re([{,]\s*\{\s*(?:"([^"]*)"\s*,)?)re");
  int lists = 0;
  static const std::regex type_pattern("Route(?:Actions|List)<");
  for (std::sregex_iterator found_type(text.begin(), text.end(), type_pattern), end_type;
       found_type != end_type; ++found_type) {
    const auto type = static_cast<std::size_t>(found_type->position());
    const auto start = text.find('{', type);
    const auto end = text.find("};", type);
    if (start == std::string::npos || end == std::string::npos || text.find(';', type) < start) {
      throw std::runtime_error("route list without names in " + file);
    }
    const auto list = text.substr(start, end + 1 - start);
    std::set<std::string> found;
    for (std::sregex_iterator match(list.begin(), list.end(), entry_pattern), last; match != last;
         ++match) {
      const auto name = (*match)[1].str();
      if (naim::operations::RouteTable::Instance().Find(name) == nullptr) {
        throw std::runtime_error("unknown route " + name + " in " + file);
      }
      if (!found.insert(name).second) {
        throw std::runtime_error("repeated route " + name + " in " + file);
      }
    }
    if (found.empty()) {
      throw std::runtime_error("route list without a name in " + file);
    }
    *names += static_cast<int>(found.size());
    ++lists;
  }
  return lists;
}

void ExpectFault(const std::string& text) {
  int names = 0;
  try {
    CheckFile("sample", text, &names);
  } catch (const std::runtime_error&) {
    return;
  }
  throw std::runtime_error("the check must find the fault in: " + text);
}

}  // namespace

int route_lists_tests() {
  const std::string list = "static const RouteActions<bool> a";
  ExpectFault(list + R"({{"planes.lst", true}};)");
  ExpectFault(list + R"({{"planes.list", true},
      {"planes.list", true}};)");
  ExpectFault(list + R"({{"planes.list", true},
      {"planes_get", true}};)");
  ExpectFault(list + R"({{"planes.list", true}, {kName, true}};)");
  ExpectFault(list + "{kNames};");
  ExpectFault("const RouteActions<bool>& a = Lists();");
  ExpectFault(R"(static const RouteList<bool> a{{"planes.lst", true}};)");

  int lists = 0;
  int names = 0;
  for (const auto* folder : {NAIM_API_SOURCE_DIR, NAIM_CONTROLLER_SOURCE_DIR}) {
    for (const auto& entry : std::filesystem::recursive_directory_iterator(folder)) {
      const auto file = entry.path().generic_string();
      if (!file.ends_with(".cpp") || file.ends_with("_tests.cpp")) {
        continue;
      }
      std::ifstream input(entry.path());
      const std::string text{std::istreambuf_iterator<char>(input), {}};
      lists += CheckFile(file, text, &names);
    }
  }
  // A smaller number is right only when a group was removed.
  if (lists < 68 || names < 432) {
    throw std::runtime_error("the route lists were not found: " + std::to_string(lists) + ", " +
                             std::to_string(names));
  }
  std::cout << "ok: " << lists << " route lists with " << names << " names\n";
  return 0;
}
