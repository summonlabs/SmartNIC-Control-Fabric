// The service: one bad request must not cost anyone else anything.
// Copyright 2026 Summon Software Labs.
#include "contract.hpp"
#include "sncf/transport.hpp"

namespace {

using namespace contract;

SNCF_TEST(a_request_that_is_no_object_is_refused) {
  Harness harness;
  auto fabric = require(harness.open());
  auto server = Server::start(*fabric, Server::Options{});
  CONTRACT_ACCEPTED(server);
  auto client = Client::connect("127.0.0.1", server.value()->port());
  CONTRACT_ACCEPTED(client);
  for (const char* payload : {"[]", "1", "\"op\"", "null"}) {
    CONTRACT_REFUSED(client.value()->call_raw_payload(payload), RefusedMalformedInput);
  }
  CONTRACT_ACCEPTED(client.value()->call("ping", Value::object({})));
  server.value()->stop();
}

SNCF_TEST(a_redelivered_activation_is_answered_over_the_wire) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  auto server = Server::start(*fabric, Server::Options{});
  CONTRACT_ACCEPTED(server);
  auto client = Client::connect("127.0.0.1", server.value()->port());
  CONTRACT_ACCEPTED(client);
  const Value arguments = Value::object({
      {"command", Value::uint_value(900)},
      {"device", Value::uint_value(topology.device.value())},
      {"incarnation", Value::uint_value(topology.incarnation.value())},
      {"instance", Value::uint_value(0)},
      {"lease_ttl_ns", Value::uint_value(0)},
      {"package", Value::uint_value(topology.package.value())},
      {"policy_generation", Value::uint_value(0)},
      {"port", Value::uint_value(1)},
      {"principal", Value::uint_value(7)},
      {"queue", Value::uint_value(1)},
      {"smartnic", Value::uint_value(topology.smartnic.value())},
  });
  auto first = client.value()->call("activate", arguments);
  CONTRACT_ACCEPTED(first);
  auto again = client.value()->call("activate", arguments);
  CONTRACT_ACCEPTED(again);
  for (const char* key : {"attempt", "generation", "instance", "lease", "scope", "sequence", "token"}) {
    SNCF_CHECK(*again.value().find(key) == *first.value().find(key));
  }
  server.value()->stop();
}

}  // namespace
