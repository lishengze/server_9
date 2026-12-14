#include "mock_server.h"
#include <iostream>
#include <unistd.h>
using namespace mock_server;
int main(int argc, char **argv) {
  std::string config, run = "manual", output;
  int rd = -1, wr = -1;
  try {
    bool validate = false;
    for (int i = 1; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--validate") {
        validate = true;
        continue;
      }
      if (a == "--help") {
        std::cout << "mock_server --config FILE [--run-id ID --output DIR "
                     "--validate]\n";
        return 0;
      }
      if (i + 1 == argc)
        throw std::runtime_error("missing argument value");
      std::string v = argv[++i];
      if (a == "--config")
        config = v;
      else if (a == "--run-id")
        run = v;
      else if (a == "--output")
        output = v;
      else if (a == "--control-read")
        rd = std::stoi(v);
      else if (a == "--control-write")
        wr = std::stoi(v);
      else
        throw std::runtime_error("unknown option " + a);
    }
    if (config.empty())
      throw std::runtime_error("--config required");
    auto j = read_json(config);
    if (validate) {
      ScenarioCatalog catalog(j);
      ClientRegistry clients(j["clients"], catalog.limits());
      std::cout << "configuration valid\n";
      return 0;
    }
    if (output.empty())
      output = std::string(MOCK_ROOT) + "/runs/" + run;
    MockServer server(j, run, output, rd, wr);
    return server.run();
  } catch (const std::exception &e) {
    if (wr >= 0) {
      try {
        Json fatal = object();
        fatal.set("v", number(1));
        fatal.set("run_id", Json(run));
        fatal.set("type", Json("fatal"));
        fatal.set("event_seq", number(1));
        fatal.set("code", Json("STARTUP_ERROR"));
        fatal.set("message", Json(std::string(e.what()).substr(0, 2048)));
        auto line = dump(fatal) + "\n";
        nonblocking(wr);
        ::write(wr, line.data(), line.size());
      } catch (...) {
      }
    }
    std::cerr << "mock_server: " << e.what() << '\n';
    return 2;
  }
}
