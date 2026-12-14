#include "protocol_codec.h"
#include <arpa/inet.h>
#include <cstring>
#include <iostream>
using namespace mock_server;
void require(bool ok, const char *why) {
  if (!ok)
    throw std::runtime_error(why);
}
template <class F> void rejects(F f, const char *why) {
  try {
    f();
  } catch (const std::exception &) {
    return;
  }
  throw std::runtime_error(why);
}
int main(int argc, char **argv) {
  try {
    ProtocolCodec c98("98"), fte("gewei"), fpga("fpga");
    auto bytes = c98.encode(0, object());
    std::vector<char> expected(52, 0);
    expected[12] = 32;
    for (size_t i = 16; i < 48; ++i)
      expected[i] = 32;
    expected[51] = 32;
    require(bytes == expected, "98 heartbeat exact wire");
    require(fte.encode(3, object()) ==
                std::vector<char>({0, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 3}),
            "FTE big-endian heartbeat");
    std::vector<char> g1(16, 0);
    g1[0] = char(0xd4);
    g1[1] = 7;
    require(fpga.encode(2004, object()) == g1, "G1 header-only heartbeat");
    // Request and answer share id 190001 but use distinct current vendor
    // bodies.
    Json cancel = parse_json(R"({"client_seq_id":99,"orig_cli_ord_no":1234})");
    auto request = c98.encode(190001, cancel, false),
         answer = c98.encode(190001, cancel, true);
    require(request.size() != answer.size(),
            "98 cancel response used request body");
    require(integer(c98.decode(answer, true).fields, "orig_cli_ord_no") == 1234,
            "98 original order identity");
    auto login = parse_json(
        R"({"client_seq_id":1,"cust_id":"C1","fund_account_array":[{"fund_account_id":"F1","branch_id":"B1","account_array":[{"account_id":"A1","market_id":101}]}],"key_error_msg":"configured failure","key_error_code":"E","permisson_error_code":123})");
    auto login_frame = c98.encode(800006, login);
    auto decoded = c98.decode(login_frame, true).fields;
    require(text(decoded["fund_account_array"][0]["account_array"][0],
                 "account_id") == "A1",
            "nested 98 group length prefix");
    require(integer(decoded, "permisson_error_code") == 123, "98 failure code");
    Json reject = parse_json(
        R"({"reject":{"rej_msg_id":1001},"original":{"cust_req_no":987,"order_qty":100,"board_no":1,"user_id":2}})");
    auto rej = fpga.decode(fpga.encode(2008, reject), true);
    require(integer(rej.fields["original"], "cust_req_no") == 987,
            "G1 reject original body");
    rejects([&] { c98.decode({}); }, "empty frame accepted");
    auto broken = bytes;
    broken.back() ^= 1;
    rejects([&] { c98.decode(broken); }, "checksum accepted");
    broken.assign(16, 0);
    uint32_t huge = UINT32_MAX;
    std::memcpy(broken.data() + 12, &huge, 4);
    rejects([&] { c98.frame_size(broken, 1u << 20); },
            "length overflow accepted");
    rejects(
        [&] {
          fte.encode(
              2001,
              parse_json(
                  R"({"fund_account_id":"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"})"));
        },
        "overlong identity silently truncated");
    rejects([&] { fpga.encode(2001, parse_json(R"({"user_id":65536})")); },
            "narrow integer truncated");
    rejects([&] { fpga.encode(2001, parse_json(R"({"invented_error":4})")); },
            "unknown field accepted");
    require(parse_json(dump(Json(std::string(1, '\0')))).as_string() ==
                std::string(1, '\0'),
            "NUL JSON roundtrip");
    size_t groups = 0;
    if (argc > 1) {
      auto messages = read_json(argv[1]);
      for (auto &key : messages.keys()) {
        uint32_t id = std::stoul(key);
        for (bool response : {false, true}) {
          auto defaults = c98.defaults(id, response);
          auto b = c98.encode(id, defaults, response);
          c98.decode(b, response);
          ++groups;
        }
      }
    }
    for (uint32_t id : {1001, 2001, 1002, 2002, 1009, 2009, 1003, 1005, 1006,
                        1010, 1004, 9, 3, 2003, 2004, 2005, 2010}) {
      auto b = fte.encode(id, fte.defaults(id));
      fte.decode(b, true);
      ++groups;
    }
    for (uint32_t id : {1001, 1002, 1003, 1004, 1005, 2001, 2002, 2003, 2004,
                        2005, 2006, 2007}) {
      auto b = fpga.encode(id, fpga.defaults(id));
      fpga.decode(b, true);
      ++groups;
    }
    std::cout << "PASS exact wire fixtures, nested 98 groups, cancel "
                 "dual-body, G1 rejection, invalid inputs; "
              << groups << " default layouts\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "FAIL " << e.what() << '\n';
    return 1;
  }
}
