#include "protocol_codec.h"
#include <iomanip>
#include <iostream>
using namespace mock_server;
int main(int argc, char **argv) {
  try {
    if (argc < 3)
      throw std::runtime_error(
          "mock_wire PROTOCOL MESSAGE [defaults|encode|decode] [request]");
    ProtocolCodec c(argv[1]);
    uint32_t id = std::stoul(argv[2]);
    std::string op = argc > 3 ? argv[3] : "defaults";
    bool response = argc < 5 || std::string(argv[4]) != "request";
    if (op == "defaults")
      std::cout << dump(c.defaults(id, response));
    else if (op == "encode") {
      std::string input((std::istreambuf_iterator<char>(std::cin)), {});
      auto b = c.encode(id, parse_json(input), response);
      for (unsigned char x : b)
        std::cout << std::hex << std::setw(2) << std::setfill('0')
                  << unsigned(x);
    } else if (op == "decode") {
      std::string hex;
      std::cin >> hex;
      if (hex.size() % 2)
        throw std::runtime_error("odd hex");
      std::vector<char> b;
      for (size_t i = 0; i < hex.size(); i += 2)
        b.push_back(char(std::stoul(hex.substr(i, 2), nullptr, 16)));
      std::cout << dump(c.decode(b, response).fields);
    } else
      throw std::runtime_error("unknown operation");
    std::cout << '\n';
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 2;
  }
}
