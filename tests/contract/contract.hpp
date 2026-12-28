// Shared by the contract programs: each holds one file of cases and the main
// function of the test suite.
// Copyright 2026 Summon Software Labs.
#ifndef SNCF_TESTS_CONTRACT_CONTRACT_HPP
#define SNCF_TESTS_CONTRACT_CONTRACT_HPP

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "sncf/fabric.hpp"
#include "sncf/persistence.hpp"
#include "test_framework.hpp"
#include "test_support.hpp"

// The scripted children of the main suite have no part in these programs.
int sncf_run_crash_writer(const std::string& store, const std::string& point);
int sncf_run_fork_child(const std::string& store, const std::string& mode);
int sncf_run_crash_writer(const std::string&, const std::string&) { return 127; }
int sncf_run_fork_child(const std::string&, const std::string&) { return 127; }

namespace contract {

using namespace sncf;
using sncf_test::Activation;
using sncf_test::digest_of;
using sncf_test::Harness;
using sncf_test::TempDir;
using sncf_test::Topology;

template <class T>
std::unique_ptr<Fabric> require(Result<T> opened) {
  if (!opened.ok()) {
    ::sncf_test::fail(__FILE__, __LINE__,
                      std::string("the store was refused: ") + std::string(reason_name(opened.code())) +
                          " - " + opened.status().detail());
  }
  return std::move(opened.value());
}

/// Checks a refusal and says what came instead.
template <class T>
void refused_with(const Result<T>& result, ReasonCode code, int line) {
  if (result.ok()) {
    ::sncf_test::fail(__FILE__, line, "the call was accepted");
  }
  if (result.code() != code) {
    ::sncf_test::fail(__FILE__, line,
                      std::string("refused for another reason: ") + std::string(reason_name(result.code())) +
                          " - " + result.status().detail());
  }
}
#define CONTRACT_REFUSED(expression, code) ::contract::refused_with((expression), ReasonCode::code, __LINE__)

template <class T>
void accepted(const Result<T>& result, int line) {
  if (!result.ok()) {
    ::sncf_test::fail(__FILE__, line,
                      std::string("refused: ") + std::string(reason_name(result.code())) + " - " +
                          result.status().detail());
  }
}
#define CONTRACT_ACCEPTED(expression) ::contract::accepted((expression), __LINE__)

inline std::string read_file(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

inline void write_file(const std::filesystem::path& path, const std::string& bytes) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

inline ObservationRequest observation(Harness& harness, const Topology& topology, bool present,
                                      TimestampNs observed_at) {
  ObservationRequest request;
  request.header = harness.next_header();
  request.source = EvidenceSource::SyntheticFixture;
  request.payload_digest = digest_of('c');
  request.observed_at = observed_at;
  request.synthetic = true;
  request.smartnic = topology.smartnic;
  request.device = topology.device;
  request.incarnation = topology.incarnation;
  request.present = present;
  request.capability_generation = topology.capability_generation;
  request.compatibility_generation = topology.compatibility_generation;
  return request;
}

inline CapabilityEvidenceRequest evidence(Harness& harness, const Topology& topology, TimestampNs observed_at) {
  CapabilityEvidenceRequest request;
  request.header = harness.next_header();
  request.source = EvidenceSource::SyntheticFixture;
  request.payload_digest = digest_of('b');
  request.observed_at = observed_at;
  request.synthetic = true;
  request.smartnic = topology.smartnic;
  request.device = topology.device;
  request.incarnation = topology.incarnation;
  request.model = topology.model;
  request.capability_generation = topology.capability_generation;
  request.compatibility_generation = topology.compatibility_generation;
  request.firmware = topology.firmware;
  request.capabilities = {CapabilityCode::PacketParsing, CapabilityCode::QueueSteering};
  return request;
}

inline ReverifyEvidenceRequest reverification(Harness& harness, const Topology& topology) {
  ReverifyEvidenceRequest request;
  request.header = harness.next_header();
  request.source = EvidenceSource::SyntheticFixture;
  request.payload_digest = digest_of('e');
  request.observed_at = harness.clock().now();
  request.device = topology.device;
  request.incarnation = topology.incarnation;
  return request;
}

/// Makes the evidence of a topology current again.
inline void refresh(Fabric& fabric, Harness& harness, const Topology& topology) {
  CONTRACT_ACCEPTED(fabric.submit_capability_evidence(evidence(harness, topology, harness.clock().now())));
  CONTRACT_ACCEPTED(fabric.submit_observation(observation(harness, topology, true, harness.clock().now())));
}

inline ActivateRequest activation(Harness& harness, const Topology& topology, PortId port) {
  ActivateRequest request;
  request.header = harness.next_header();
  request.smartnic = topology.smartnic;
  request.device = topology.device;
  request.incarnation = topology.incarnation;
  request.package = topology.package;
  request.port = port;
  request.queue = QueueId::from_value(1);
  return request;
}

inline PortId port(std::uint16_t value) { return PortId::from_value(value); }

/// The requirements of the package `build_topology` registers.
inline RegisterPackageRequest package(Harness& harness, const Topology& topology, SemVer version) {
  RegisterPackageRequest request;
  request.header = harness.next_header();
  request.name = "flow-classifier";
  request.version = version;
  request.digest = digest_of('a');
  request.supported_models = {topology.model};
  request.required_capabilities = {CapabilityCode::PacketParsing, CapabilityCode::QueueSteering};
  request.min_capability_generation = CapabilityGeneration::from_value(2);
  request.compatibility.min = CompatibilityGeneration::from_value(5);
  request.compatibility.max = CompatibilityGeneration::from_value(12);
  request.min_firmware = SemVer{2, 0, 0};
  request.demand.ports = 1;
  request.demand.queues = 8;
  request.demand.memory_bytes = 1U << 20U;
  request.exclusive_scope = true;
  request.layout_revision = LayoutRevision::from_value(3);
  return request;
}

inline InstanceRecord instance_of(const Fabric& fabric, FunctionInstanceId id) {
  auto found = fabric.inspect_instance(id);
  CONTRACT_ACCEPTED(found);
  return found.value();
}

inline EffectReportRequest effect(Harness& harness, const InstanceRecord& instance, EffectOutcome outcome) {
  EffectReportRequest report;
  report.header = harness.next_header();
  report.instance = instance.id;
  report.attempt = instance.current_attempt;
  report.generation = instance.deployment_generation;
  report.token = instance.token;
  report.outcome = outcome;
  report.source = EvidenceSource::SyntheticFixture;
  report.payload_digest = digest_of('d');
  report.observed_at = harness.clock().now();
  report.synthetic = true;
  report.detail = "synthetic report";
  return report;
}

inline AcquireAuthorityRequest acquisition(Harness& harness, const InstanceRecord& instance) {
  AcquireAuthorityRequest request;
  request.header = harness.next_header();
  request.instance = instance.id;
  request.scope = ExclusiveScope{instance.smartnic, instance.device, instance.port};
  return request;
}

inline WithdrawRequest withdrawal(Harness& harness, const Fabric& fabric, const InstanceRecord& instance) {
  WithdrawRequest request;
  request.header = harness.next_header();
  request.instance = instance.id;
  request.claim = sncf_test::claim_for(instance, fabric);
  return request;
}

}  // namespace contract

#endif  // SNCF_TESTS_CONTRACT_CONTRACT_HPP
