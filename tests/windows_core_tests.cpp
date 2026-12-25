#include <exception>
#include <iostream>
#include <string_view>

int node_lock_tests();
int hostd_assignment_lock_tests();
int hostd_file_support_tests();

int main(int argc, char **argv) {
  try {
    if (argc == 2) {
      const std::string_view suite(argv[1]);
      if (suite == "node_lock")
        return node_lock_tests();
      if (suite == "hostd_assignment_lock")
        return hostd_assignment_lock_tests();
      if (suite == "hostd_file_support")
        return hostd_file_support_tests();
    }
    std::cerr << "Select a Windows Core test suite.\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
  }
  return 1;
}
