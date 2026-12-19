#include <cstring>

#include "test.hpp"

int main(int argc, char** argv) {
  int broken = 0, count = 0;
  for (auto& test : all_tests()) {
    if (argc > 1 && test.name.find(argv[1]) == std::string::npos) continue;
    int before = failures();
    try {
      test.run();
    } catch (const std::exception& e) {
      ++failures();
      std::cerr << "  threw: " << e.what() << "\n";
    }
    ++count;
    bool ok = failures() == before;
    broken += !ok;
    if (!ok) std::cerr << "FAILED " << test.name << "\n";
  }
  std::cout << count - broken << " of " << count << " tests passed\n";
  return broken ? 1 : 0;
}
