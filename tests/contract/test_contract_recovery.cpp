// Restart and redelivery: nothing comes back to life, nothing happens twice.
// Copyright 2026 Summon Software Labs.
#include "contract.hpp"

namespace {

using namespace contract;

SNCF_TEST(every_attempt_in_flight_becomes_ambiguous) {
  Harness harness;
  Activation granted;
  {
    auto fabric = require(harness.open());
    const Topology topology = sncf_test::build_topology(*fabric, harness);
    granted = sncf_test::activate_new_instance(*fabric, harness, topology);
    // The holder gave its lease back; the order is still on its way.
    ReleaseAuthorityRequest release;
    release.header = harness.next_header();
    release.instance = granted.instance;
    release.lease = granted.lease;
    release.token = granted.token;
    CONTRACT_ACCEPTED(fabric->release_authority(release));
  }
  auto fabric = require(harness.reopen());
  const InstanceRecord instance = instance_of(*fabric, granted.instance);
  SNCF_CHECK(instance.pending_intent_ambiguous);
  SNCF_CHECK(instance.attempts.back().phase == AttemptPhase::Ambiguous);
}

SNCF_TEST(a_redelivered_activation_gets_its_grant) {
  Harness harness;
  ActivateRequest request;
  ActivationGrant first;
  {
    auto fabric = require(harness.open());
    const Topology topology = sncf_test::build_topology(*fabric, harness);
    request = activation(harness, topology, port(1));
    auto granted = fabric->activate(request);
    CONTRACT_ACCEPTED(granted);
    first = granted.value();
    auto again = fabric->activate(request);
    CONTRACT_ACCEPTED(again);
    SNCF_CHECK(again.value().outcome.duplicate);
    SNCF_CHECK(again.value().instance == first.instance);
    SNCF_CHECK(again.value().attempt == first.attempt);
    SNCF_CHECK(again.value().generation == first.generation);
    SNCF_CHECK(again.value().lease == first.lease);
    SNCF_CHECK(again.value().token == first.token);
    SNCF_CHECK(again.value().scope == first.scope);
    SNCF_CHECK(again.value().outcome.sequence == first.outcome.sequence);
    CONTRACT_ACCEPTED(fabric->compact());
  }
  auto again = require(harness.reopen())->activate(request);
  CONTRACT_ACCEPTED(again);
  SNCF_CHECK(again.value().instance == first.instance);
  SNCF_CHECK(again.value().attempt == first.attempt);
}

SNCF_TEST(a_redelivered_acquisition_gets_its_lease) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  const Activation granted = sncf_test::activate_new_instance(*fabric, harness, topology);
  harness.advance(seconds(31));
  const AcquireAuthorityRequest request = acquisition(harness, instance_of(*fabric, granted.instance));
  auto first = fabric->acquire_authority(request);
  CONTRACT_ACCEPTED(first);
  auto again = fabric->acquire_authority(request);
  CONTRACT_ACCEPTED(again);
  SNCF_CHECK(again.value().lease == first.value().lease);
  SNCF_CHECK(again.value().token == first.value().token);
  SNCF_CHECK(again.value().expires_at == first.value().expires_at);
}

SNCF_TEST(a_command_identity_answers_for_its_own_operation) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  const ObservationRequest seen = observation(harness, topology, true, harness.clock().now());
  CONTRACT_ACCEPTED(fabric->submit_observation(seen));
  ActivateRequest request = activation(harness, topology, port(1));
  request.header = seen.header;
  // Nothing was activated under this identity, so nothing may say it was.
  CONTRACT_REFUSED(fabric->activate(request), RefusedDuplicateIdentity);
}

SNCF_TEST(a_full_floor_table_forgets_no_command) {
  FabricConfig config;
  config.max_dedupe_entries = 2;
  Harness harness(config);
  auto fabric = require(harness.open());
  RegisterSmartNicRequest request;
  request.port_count = 1;
  for (std::uint64_t principal = 1; principal <= 6; ++principal) {
    request.header.command = CommandId::from_value(10U * principal);
    request.header.principal = PrincipalId::from_value(principal);
    request.label = "nic-" + std::to_string(principal);
    CONTRACT_ACCEPTED(fabric->register_smartnic(request));
  }
  request.header.command = CommandId::from_value(10);
  request.header.principal = PrincipalId::from_value(1);
  request.label = "nic-1";
  CONTRACT_REFUSED(fabric->register_smartnic(request), RefusedReplayWindowExceeded);
}

SNCF_TEST(an_instance_needs_room_for_an_attempt) {
  FabricConfig config;
  config.max_attempts_per_instance = 0;
  Harness harness(config);
  CONTRACT_REFUSED(harness.open(), RefusedInvalidRange);
}

}  // namespace
