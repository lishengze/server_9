#include "connection_session.h"
#include "scenario_engine.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/socket.h>
#include <unistd.h>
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
Json base() {
  return parse_json(
      R"({"schema_version":1,"pair":"98+gewei","endpoints":[{"group":"g","id":"a","role":"c98","port":0},{"group":"g","id":"b","role":"gewei","port":0}],"clients":[{"group":"g","id":"c","fields":{"fund_account_id":"F","cust_id":"C","branch_id":"B","account_id":"A"}}],"templates":{"beat":{"protocol":"98","message":0,"fields":{}}},"rules":[]})");
}
Event incoming(std::string kind, uint32_t message = 0) {
  Event e;
  e.kind = kind;
  e.group = "g";
  e.endpoint = "a";
  e.role = "c98";
  e.protocol = "98";
  e.connection = {1, 1};
  e.message = message;
  e.fields = object();
  return e;
}
int main(int argc, char **argv) {
  try {
    std::string dir = argc > 1 ? argv[1] : ".";
    std::filesystem::create_directories(dir);
    rejects([] { parse_json("{\"a\":1,\"a\":2}"); }, "duplicate JSON accepted");
    rejects([] { parse_json("9223372036854775808"); }, "overflow accepted");
    rejects([] { parse_json("1.25"); }, "float accepted");
    rejects(
        [] {
          evaluate(parse_json(R"({"op":"add","args":[9223372036854775807,1]})"),
                   object());
        },
        "expression overflow accepted");
    auto config = base();
    config["rules"] = parse_json(
        R"([{"id":"select","scope":"group","match":{"meta.kind":"message","meta.message":0},"steps":[{"action":"send","template":"beat"},{"action":"select","branches":[{"match":{"meta.kind":"gate","event.name":"cancel"},"steps":[{"action":"send","template":"beat"}]},{"after_ms":10,"steps":[{"action":"fail","reason":"losing timer ran"}]}]}]}])");
    ScenarioCatalog catalog(config);
    ClientRegistry clients(config["clients"], catalog.limits());
    RunReport report("runtime", dir + "/events.jsonl", 1u << 20);
    ProtocolCodec c98("98"), fast("gewei");
    std::vector<PendingFrame> sent;
    Transport transport;
    transport.send = [&](ConnectionToken, PendingFrame f) {
      sent.push_back(std::move(f));
    };
    transport.close = [](ConnectionToken) {};
    transport.listen = [](const std::string &, const std::string &, bool) {};
    transport.resolve = [](const std::string &, const std::string &,
                           const std::string &) {
      return std::vector<ConnectionToken>{{1, 1}};
    };
    transport.endpoints = [] { return object(); };
    transport.cancel_frames = [](uint64_t, uint64_t) {};
    transport.bind = [](ConnectionToken, const std::string &, bool) {};
    transport.pending_bytes = [] { return size_t(0); };
    ScenarioEngine engine(catalog, clients, report, transport, c98, fast);
    engine.dispatch(incoming("message"));
    require(sent.size() == 1, "send not queued before gate");
    auto gate = incoming("gate");
    gate.fields.set("name", Json("cancel"));
    engine.dispatch(gate);
    require(sent.size() == 2, "gate branch not taken");
    engine.tick(now_ms() + 100);
    require(integer(engine.status(), "pending_required") == 0,
            "losing timer survived");
    rejects([&] { engine.dispatch(gate); }, "orphan gate accepted");
    // Highest priority wins even when two lower-priority candidates tie
    // earlier.
    config["rules"] = parse_json(
        R"([{"id":"a","priority":1,"match":{"meta.kind":"message"},"steps":[{"action":"fail"}]},{"id":"b","priority":1,"match":{"meta.message":0},"steps":[{"action":"fail"}]},{"id":"c","priority":2,"match":{"meta.kind":"message","meta.group":"g"},"steps":[{"action":"end"}]}])");
    ScenarioCatalog priority(config);
    ScenarioEngine prioritized(priority, clients, report, transport, c98, fast);
    prioritized.dispatch(incoming("message"));
    require(integer(prioritized.status()["hits"], "c") == 1,
            "highest priority not selected");
    config["rules"][2]["priority"] = number(1);
    ScenarioCatalog ambiguous(config);
    ScenarioEngine collision(ambiguous, clients, report, transport, c98, fast);
    rejects([&] { collision.dispatch(incoming("message")); },
            "rule ambiguity not rejected");
    // Recovery notifications must not revive a connection already removed by
    // its owner.
    auto recover_config = base();
    recover_config["rules"] = parse_json(
        R"([{"id":"recover","scope":"group","disconnect":"await_reconnect","match":{"meta.kind":"message","meta.message":0},"steps":[{"action":"delay","ms":10},{"action":"resume_send","template":"beat"}]}])");
    ScenarioCatalog recovery_catalog(recover_config);
    bool alive = false;
    Transport recovery_transport = transport;
    recovery_transport.resolve = [&](const std::string &, const std::string &,
                                     const std::string &) {
      return alive ? std::vector<ConnectionToken>{{2, 2}}
                   : std::vector<ConnectionToken>{};
    };
    ScenarioEngine recovery(recovery_catalog, clients, report,
                            recovery_transport, c98, fast);
    recovery.dispatch(incoming("message"));
    require(recovery.next_due() != INT64_MAX, "timer was not registered");
    recovery.on_disconnect(incoming("disconnected"));
    require(recovery.next_due() == INT64_MAX,
            "disconnected timer was not removed");
    PendingFrame ready;
    ready.completion = incoming("sent", 3);
    ready.completion.connection = {2, 2};
    size_t before = sent.size();
    recovery.sent(ready);
    recovery.tick(now_ms() + 20);
    require(sent.size() == before &&
                integer(recovery.status(), "pending_required") == 1,
            "dead channel notification revived flow");
    alive = true;
    recovery.sent(ready);
    recovery.tick(now_ms() + 20);
    require(sent.size() == before + 1 &&
                integer(recovery.status(), "pending_required") == 0,
            "live recovery failed");
    // A sync snapshot must not release records remembered after it began.
    auto sync_config = base();
    sync_config["templates"]["ack"] = parse_json(
        R"({"protocol":"98","message":290001,"fields":{"fund_account_id":"F","cust_id":"C","branch_id":"B","client_seq_id":1}})");
    sync_config["rules"] = parse_json(
        R"([{"id":"sync","scope":"group","match":{"meta.kind":"message","meta.message":5},"steps":[{"action":"replay"}]},{"id":"order","match":{"meta.kind":"message","meta.message":100101},"steps":[{"action":"remember","template":"ack"},{"action":"send","template":"ack"}]}])");
    auto sync_event = incoming("message", 5);
    sync_event.fields =
        parse_json(R"({"no_parition_array":[{"partition":1,"index":0}]})");
    auto order_event = incoming("message", 100101);
    order_event.fields =
        parse_json(R"({"fund_account_id":"F","client_seq_id":1})");
    ScenarioCatalog sync_catalog(sync_config);
    ScenarioEngine sync_engine(sync_catalog, clients, report, transport, c98,
                               fast);
    sent.clear();
    sync_engine.dispatch(sync_event);
    require(sent.size() == 1 && sent.front().completion.kind == "sync_done",
            "initial sync end missing");
    auto old_end = sent.front();
    sync_engine.dispatch(order_event);
    sync_engine.sent(old_end);
    require(sent.size() == 1 && integer(sync_engine.status(), "deferred") == 1,
            "old sync released a newly blocked partition");
    sync_engine.dispatch(sync_event);
    require(sent.size() == 4 &&
                integer(sent[1].completion.fields, "index") == 1 &&
                integer(sent[2].completion.fields, "index") == 2,
            "next sync did not replay blocked records in order");
    auto covered_end = sent.back();
    sync_engine.sent(covered_end);
    require(integer(sync_engine.status(), "deferred") == 0,
            "covered sync did not release partition");
    sync_engine.dispatch(order_event); // A later remember in the same partition
                                       // needs a new sync.
    require(sent.size() == 4, "new remember was not blocking");
    sync_engine.dispatch(sync_event);
    auto latest_end = sent.back();
    sync_engine.sent(latest_end);
    require(integer(sync_engine.status(), "deferred") == 0,
            "new remembered record did not recover");

    // Cancel arriving while sync is in flight must discard unsent deferred
    // fills.
    auto cancel_config = sync_config;
    cancel_config["rules"][1]["steps"] = parse_json(
        R"([{"action":"send","template":"ack","retain":true},{"action":"select","branches":[{"match":{"meta.kind":"message","meta.message":190001},"steps":[{"action":"end"}]},{"after_ms":1000,"steps":[{"action":"fail"}]}]}])");
    ScenarioCatalog cancel_catalog(cancel_config);
    ScenarioEngine cancel_engine(cancel_catalog, clients, report, transport,
                                 c98, fast);
    sent.clear();
    cancel_engine.dispatch(sync_event);
    auto cancel_end = sent.front();
    cancel_engine.dispatch(order_event);
    require(integer(cancel_engine.status(), "deferred") == 1,
            "fill was not deferred by sync");
    auto cancel_event = incoming("message", 190001);
    cancel_event.fields = order_event.fields;
    cancel_engine.dispatch(cancel_event);
    cancel_engine.sent(cancel_end);
    require(sent.size() == 1 &&
                integer(cancel_engine.status(), "deferred") == 0,
            "cancelled deferred fill was sent after sync");
    cancel_engine.dispatch(sync_event);
    require(sent.size() == 2 && sent.back().completion.kind == "sync_done",
            "cancelled retained fill reappeared in replay");
    // A frame already partially written still completes; its retained history
    // becomes replayable after the connection reports that completion.
    PendingFrame completed;
    completed.flow = 2;
    completed.completion = order_event;
    completed.completion.fields.set("partition", number(1));
    completed.completion.fields.set("index", number(1));
    cancel_engine.sent(completed);
    auto second_end = sent.back();
    cancel_engine.sent(second_end);
    cancel_engine.dispatch(sync_event);
    require(sent.size() == 4 &&
                integer(sent[2].completion.fields, "index") == 1,
            "completed partial frame disappeared from retained history");
    // Once history enters a group sync batch, cancelling its original order
    // must not remove that history while leaving an overstated sync end.
    auto history_config = cancel_config;
    history_config["rules"][1]["steps"][0]["action"] = Json("remember");
    ScenarioCatalog history_catalog(history_config);
    auto history_transport = transport;
    history_transport.cancel_frames = [&](uint64_t flow, uint64_t epoch) {
      for (auto it = sent.begin(); it != sent.end();)
        if (it->flow == flow && it->epoch < epoch && it->offset == 0)
          it = sent.erase(it);
        else
          ++it;
    };
    ScenarioEngine history(history_catalog, clients, report, history_transport,
                           c98, fast);
    sent.clear();
    history.dispatch(order_event);
    history.dispatch(sync_event);
    require(sent.size() == 2, "remembered history not queued for sync");
    history.dispatch(cancel_event);
    require(sent.size() == 2 &&
                integer(sent[0].completion.fields, "index") == 1,
            "order cancellation removed history from active sync batch");
    auto history_frame = sent[0], history_end = sent[1];
    history.sent(history_frame);
    history.sent(history_end);
    auto lost_config = sync_config;
    lost_config["rules"][1]["steps"] =
        parse_json(R"([{"action":"send","template":"ack"}])");
    ScenarioCatalog lost_catalog(lost_config);
    ScenarioEngine lost(lost_catalog, clients, report, transport, c98, fast);
    sent.clear();
    auto loss_count = integer(report.snapshot()["counts"], "required_lost");
    lost.dispatch(sync_event);
    lost.dispatch(order_event);
    require(integer(lost.status(), "deferred") == 1, "lost-frame setup");
    lost.on_disconnect(incoming("disconnected"));
    require(
        integer(report.snapshot()["counts"], "required_lost") == loss_count + 1,
        "ended flow lost a required deferred frame without failure evidence");
    // An origin disconnect invalidates its pending sends to every target,
    // including frames waiting behind another connection's sync batch.
    for (const char *policy : {"cancel", "await_reconnect", "await_98_sync"}) {
      auto cross_config = sync_config;
      auto &rule = cross_config["rules"][1];
      rule["match"] = parse_json(
          R"({"meta.kind":"message","meta.protocol":"gewei","meta.message":1003})");
      rule["disconnect"] = Json(policy);
      rule["steps"] = parse_json(
          R"([{"action":"send","template":"ack","target":"c98"},{"action":"delay","ms":1000},{"action":"end"}])");
      ScenarioCatalog cross_catalog(cross_config);
      ScenarioEngine cross(cross_catalog, clients, report, transport, c98,
                           fast);
      sent.clear();
      cross.dispatch(sync_event);
      auto sync_end = sent.front();
      auto fast_order = order_event;
      fast_order.protocol = fast_order.role = "gewei";
      fast_order.endpoint = "b";
      fast_order.message = 1003;
      fast_order.connection = {2, 2};
      cross.dispatch(fast_order);
      require(integer(cross.status(), "deferred") == 1,
              "cross-connection setup did not defer");
      auto disconnected = fast_order;
      disconnected.kind = "disconnected";
      cross.on_disconnect(disconnected);
      cross.sent(sync_end);
      require(sent.size() == 1 && integer(cross.status(), "deferred") == 0,
              "origin disconnect left a deferred send on another connection");
      cross.stop();
    }
    std::ofstream hash_input(dir + "/hash.txt");
    hash_input << "abc";
    hash_input.close();
    require(
        hash_file(dir + "/hash.txt") ==
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
        "SHA256 known vector");
    // Public connection interface: fragmented input, coalesced frames, and
    // pending-frame lifetime.
    int sockets[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair");
    Limits limits;
    EndpointSpec endpoint{"g", "a", "c98", "98", "127.0.0.1", 0, true};
    ConnectionSession connection(sockets[0], {1, 1}, endpoint, limits);
    auto frame = c98.encode(0, object());
    require(write(sockets[1], frame.data(), 7) == 7, "fragment write");
    require(connection.receive(c98).empty(), "decoded partial header");
    std::vector<char> rest(frame.begin() + 7, frame.end());
    rest.insert(rest.end(), frame.begin(), frame.end());
    require(write(sockets[1], rest.data(), rest.size()) == ssize_t(rest.size()),
            "coalesced write");
    require(connection.receive(c98).size() == 2, "coalesced messages lost");
    PendingFrame pending;
    pending.bytes = frame;
    pending.flow = 42;
    pending.required = true;
    connection.queue_send(pending);
    require(connection.pending_required(), "required frame not counted");
    connection.cancel(42, 1);
    require(!connection.pending_required(),
            "cancel did not remove old queued frame");
    pending.required = false;
    connection.queue_send(pending);
    require(!connection.pending_required(),
            "optional frame counted as required");
    require(connection.flush().size() == 1,
            "queue did not survive local flow end");
    char old[128];
    require(read(sockets[1], old, sizeof(old)) == ssize_t(frame.size()),
            "drain earlier frame");
    int small = 1024;
    setsockopt(sockets[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
    nonblocking(sockets[1]);
    Json large = object();
    large.set("key_error_msg", Json(std::string(262144, 'x')));
    PendingFrame long_frame;
    long_frame.bytes = c98.encode(800006, large);
    long_frame.flow = 88;
    auto expected = long_frame.bytes;
    connection.queue_send(long_frame);
    require(connection.flush().empty() && connection.pending_bytes() > 0,
            "partial send was not exercised");
    auto remaining = connection.pending_bytes();
    connection.cancel(88, UINT64_MAX);
    require(connection.pending_bytes() == remaining,
            "cancel discarded partially written frame");
    require(
        connection.pending_required(),
        "origin cancellation released a live target's partial required frame");
    std::vector<char> actual;
    size_t completions = 0;
    auto until = now_ms() + 2000;
    while (actual.size() < expected.size()) {
      char b[8192];
      ssize_t n;
      while ((n = read(sockets[1], b, sizeof(b))) > 0)
        actual.insert(actual.end(), b, b + n);
      completions += connection.flush().size();
      require(now_ms() < until, "partial write stalled");
    }
    require(actual == expected && completions == 1,
            "partial write corrupted frame");
    connection.queue_send(long_frame);
    require(connection.flush().empty(),
            "closing test did not create partial frame");
    pending.required = true;
    pending.flow = 99; // A different, already-ended flow still owes its frame.
    connection.queue_send(pending);
    connection.begin_close();
    require(connection.closed(), "closing state was not published");
    rejects([&] { connection.queue_send(pending); },
            "closing connection accepted a new send");
    connection.cancel(88, UINT64_MAX);
    require(connection.pending_bytes() == pending.bytes.size() &&
                connection.pending_required(),
            "closing cancellation erased an unrelated required frame");
    close(sockets[1]);
    std::cout << "PASS strict configuration, priority/conflicts, exclusive "
                 "gate/timer, fragmented/coalesced IO, queued-frame lifetime\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "FAIL " << e.what() << '\n';
    return 1;
  }
}
