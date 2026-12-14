#include "driver.h"
#include <filesystem>
#include <iostream>
#include <unistd.h>
int main(int argc, char **argv) {
  using namespace mock_server;
  try {
    bool worker = false;
    std::string test,
        server = std::filesystem::path(argv[0]).parent_path().string() +
                 "/mock_server",
        directory;
    for (int i = 1; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--worker") {
        worker = true;
        continue;
      }
      if (a == "--help") {
        std::cout << "mock_check --case FILE [--server PROGRAM --output DIR]\n";
        return 0;
      }
      if (++i == argc)
        throw std::runtime_error("missing argument");
      if (a == "--case")
        test = argv[i];
      else if (a == "--server")
        server = argv[i];
      else if (a == "--output")
        directory = argv[i];
      else
        throw std::runtime_error("unknown option");
    }
    if (test.empty())
      throw std::runtime_error("--case required");
    if (directory.empty())
      directory = std::string(MOCK_ROOT) + "/runs/" +
                  std::filesystem::path(test).stem().string() + "-" +
                  std::to_string(getpid());
    directory = std::filesystem::absolute(directory).string();
    test = std::filesystem::absolute(test).string();
    server = std::filesystem::absolute(server).string();
    return worker ? run_worker(test, server, directory)
                  : run_supervisor(std::filesystem::absolute(argv[0]).string(),
                                   test, server, directory);
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 2;
  }
}
