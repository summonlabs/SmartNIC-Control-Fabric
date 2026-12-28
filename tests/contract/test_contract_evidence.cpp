// Evidence: what a report may change, and how long it justifies a decision.
// Copyright 2026 Summon Software Labs.
#include "contract.hpp"

namespace {

using namespace contract;

TimestampNs ago(const Harness& harness, DurationNs age) {
  return TimestampNs::from_value(harness.clock().now().value() - age.value());
}

SNCF_TEST(capability_evidence_ages_until_the_decision) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  harness.advance(seconds(301));
  CONTRACT_ACCEPTED(fabric->submit_observation(observation(harness, topology, true, harness.clock().now())));
  CONTRACT_REFUSED(fabric->activate(activation(harness, topology, port(1))), RefusedExpiredEvidence);
}

SNCF_TEST(aged_evidence_can_be_revalidated) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  harness.advance(seconds(301));
  auto revalidated = fabric->reverify_evidence(reverification(harness, topology));
  CONTRACT_ACCEPTED(revalidated);
  SNCF_CHECK(revalidated.value().outcome.reason == ReasonCode::Accepted);
  CONTRACT_ACCEPTED(fabric->submit_observation(observation(harness, topology, true, harness.clock().now())));
  CONTRACT_ACCEPTED(fabric->activate(activation(harness, topology, port(1))));
}

SNCF_TEST(a_late_observation_does_not_bring_a_device_back) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  harness.advance(seconds(20));
  CONTRACT_ACCEPTED(fabric->submit_observation(observation(harness, topology, false, harness.clock().now())));
  CONTRACT_REFUSED(fabric->submit_observation(observation(harness, topology, true, ago(harness, seconds(5)))),
                   RefusedStaleEvidence);
  CONTRACT_REFUSED(fabric->activate(activation(harness, topology, port(1))),
                   RefusedEvidenceSourceUnavailable);
}

SNCF_TEST(a_late_capability_report_does_not_replace_a_newer_one) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  harness.advance(seconds(20));
  CapabilityEvidenceRequest reduced = evidence(harness, topology, harness.clock().now());
  reduced.capabilities = {CapabilityCode::PacketParsing};
  CONTRACT_ACCEPTED(fabric->submit_capability_evidence(reduced));
  CONTRACT_REFUSED(fabric->submit_capability_evidence(evidence(harness, topology, ago(harness, seconds(5)))),
                   RefusedStaleEvidence);
}

SNCF_TEST(evidence_for_another_model_justifies_nothing) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  CapabilityEvidenceRequest other = evidence(harness, topology, harness.clock().now());
  other.model = DeviceModelId::from_value(9);
  CONTRACT_ACCEPTED(fabric->submit_capability_evidence(other));
  CONTRACT_REFUSED(fabric->activate(activation(harness, topology, port(1))), RefusedConflictingEvidence);
}

SNCF_TEST(evidence_of_an_older_incarnation_is_not_revalidated) {
  Harness harness;
  auto fabric = require(harness.open());
  Topology topology = sncf_test::build_topology(*fabric, harness);
  RegisterDeviceRequest device;
  device.header = harness.next_header();
  device.smartnic = topology.smartnic;
  device.model = topology.model;
  device.incarnation = DeviceIncarnation::from_value(2);
  device.serial = "serial-0001";
  device.port = topology.port;
  CONTRACT_ACCEPTED(fabric->register_device(device));
  topology.incarnation = device.incarnation;
  CONTRACT_REFUSED(fabric->reverify_evidence(reverification(harness, topology)), RefusedStaleDeviceIncarnation);
}

SNCF_TEST(another_device_is_not_registered_unchanged) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  RegisterDeviceRequest device;
  device.header = harness.next_header();
  device.smartnic = topology.smartnic;
  device.model = topology.model;
  device.incarnation = topology.incarnation;
  device.serial = "serial-0002";
  device.port = topology.port;
  CONTRACT_REFUSED(fabric->register_device(device), RefusedDuplicateIdentity);
}

SNCF_TEST(a_package_with_other_requirements_is_not_identical) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  RegisterPackageRequest same = package(harness, topology, SemVer{1, 4, 2});
  CONTRACT_ACCEPTED(fabric->register_package(same));
  same.header = harness.next_header();
  same.min_firmware = SemVer{9, 0, 0};
  CONTRACT_REFUSED(fabric->register_package(same), RefusedDuplicateIdentity);
}

SNCF_TEST(a_refused_report_supersedes_nothing) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  CapabilityEvidenceRequest unknown = evidence(harness, topology, harness.clock().now());
  unknown.source = EvidenceSource::PolicyRuntime;
  SNCF_CHECK(!fabric->submit_capability_evidence(unknown).ok());
  SNCF_CHECK_EQ(fabric->counters().evidence_superseded, 0U);
}

SNCF_TEST(the_policy_generation_comes_with_the_request) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  ActivateRequest request = activation(harness, topology, port(1));
  request.policy_generation = PolicyGeneration::from_value(3);
  auto granted = fabric->activate(request);
  CONTRACT_ACCEPTED(granted);
  SNCF_CHECK_EQ(instance_of(*fabric, granted.value().instance).policy_generation.value(), 3U);
  request = activation(harness, topology, port(2));
  request.policy_generation = PolicyGeneration::from_value(2);
  CONTRACT_REFUSED(fabric->activate(request), RefusedSupersededGeneration);
}

}  // namespace
