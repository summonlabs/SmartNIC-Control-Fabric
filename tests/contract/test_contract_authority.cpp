// Authority: who owns a scope, and who may act under a lease.
// Copyright 2026 Summon Software Labs.
#include "contract.hpp"

namespace {

using namespace contract;

FunctionPackageId device_wide_package(Fabric& fabric, Harness& harness, const Topology& topology) {
  RegisterPackageRequest request = package(harness, topology, SemVer{7, 0, 0});
  request.exclusive_scope = false;
  auto registered = fabric.register_package(request);
  CONTRACT_ACCEPTED(registered);
  return registered.value().id;
}

SNCF_TEST(a_device_wide_function_meets_every_port) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  ActivateRequest wide = activation(harness, topology, PortId{});
  wide.package = device_wide_package(*fabric, harness, topology);
  CONTRACT_ACCEPTED(fabric->activate(wide));
  CONTRACT_REFUSED(fabric->activate(activation(harness, topology, port(2))), RefusedScopeConflict);
}

SNCF_TEST(a_port_function_meets_a_device_wide_one) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  CONTRACT_ACCEPTED(fabric->activate(activation(harness, topology, port(2))));
  ActivateRequest wide = activation(harness, topology, PortId{});
  wide.package = device_wide_package(*fabric, harness, topology);
  CONTRACT_REFUSED(fabric->activate(wide), RefusedScopeConflict);
}

SNCF_TEST(a_device_wide_function_can_be_withdrawn) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  ActivateRequest wide = activation(harness, topology, port(1));
  wide.package = device_wide_package(*fabric, harness, topology);
  auto granted = fabric->activate(wide);
  CONTRACT_ACCEPTED(granted);
  CONTRACT_ACCEPTED(
      fabric->request_withdraw(withdrawal(harness, *fabric, instance_of(*fabric, granted.value().instance))));
}

SNCF_TEST(an_instance_stays_in_the_scope_of_its_lease) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  const Activation first = sncf_test::activate_new_instance(*fabric, harness, topology);
  sncf_test::report_verified(*fabric, harness, first);
  ActivateRequest moved = activation(harness, topology, port(2));
  moved.instance = first.instance;
  moved.claim = sncf_test::claim_for(instance_of(*fabric, first.instance), *fabric);
  CONTRACT_REFUSED(fabric->activate(moved), RefusedLeaseScopeMismatch);
  SNCF_CHECK(instance_of(*fabric, first.instance).port == port(1));
}

SNCF_TEST(an_owned_scope_is_not_acquired_by_another_instance) {
  Harness harness;
  Topology topology;
  Activation first;
  {
    auto fabric = require(harness.open());
    topology = sncf_test::build_topology(*fabric, harness);
    first = sncf_test::activate_new_instance(*fabric, harness, topology);
    sncf_test::report_verified(*fabric, harness, first);
  }
  auto fabric = require(harness.reopen());
  refresh(*fabric, harness, topology);
  const Activation second = sncf_test::activate_new_instance(*fabric, harness, topology);
  // The lease of the owner runs out; its authority over the scope does not move.
  harness.advance(seconds(31));
  CONTRACT_REFUSED(fabric->acquire_authority(acquisition(harness, instance_of(*fabric, first.instance))),
                   RefusedScopeConflict);
  CONTRACT_ACCEPTED(fabric->acquire_authority(acquisition(harness, instance_of(*fabric, second.instance))));
}

SNCF_TEST(a_lease_is_released_by_its_holder) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  const Activation granted = sncf_test::activate_new_instance(*fabric, harness, topology);
  ReleaseAuthorityRequest release;
  release.header = harness.next_header();
  release.header.principal = PrincipalId::from_value(8);
  release.instance = granted.instance;
  release.lease = granted.lease;
  release.token = granted.token;
  CONTRACT_REFUSED(fabric->release_authority(release), RefusedPermissionDenied);
}

SNCF_TEST(authority_is_used_by_its_holder) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  const Activation granted = sncf_test::activate_new_instance(*fabric, harness, topology);
  WithdrawRequest request = withdrawal(harness, *fabric, instance_of(*fabric, granted.instance));
  request.header.principal = PrincipalId::from_value(8);
  CONTRACT_REFUSED(fabric->request_withdraw(request), RefusedPermissionDenied);
  request.header = harness.next_header();
  request.header.principal = PrincipalId::from_value(8);
  request.claim.principal = PrincipalId{};
  CONTRACT_REFUSED(fabric->request_withdraw(request), RefusedPermissionDenied);
}

SNCF_TEST(an_intent_has_a_command_identity) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  const Activation granted = sncf_test::activate_new_instance(*fabric, harness, topology);
  WithdrawRequest request = withdrawal(harness, *fabric, instance_of(*fabric, granted.instance));
  request.header.command = CommandId{};
  CONTRACT_REFUSED(fabric->request_withdraw(request), RefusedNilIdentity);
}

SNCF_TEST(a_rollback_waits_for_the_attempt_in_flight) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  const Activation first = sncf_test::activate_new_instance(*fabric, harness, topology);
  sncf_test::report_verified(*fabric, harness, first);
  auto newer = fabric->register_package(package(harness, topology, SemVer{2, 0, 0}));
  CONTRACT_ACCEPTED(newer);
  ActivateRequest replacement = activation(harness, topology, port(1));
  replacement.package = newer.value().id;
  replacement.instance = first.instance;
  replacement.claim = sncf_test::claim_for(instance_of(*fabric, first.instance), *fabric);
  CONTRACT_ACCEPTED(fabric->activate(replacement));
  CONTRACT_ACCEPTED(fabric->report_effect(
      effect(harness, instance_of(*fabric, first.instance), EffectOutcome::Verified)));
  // A drain is on its way to the device when the authority is taken again.
  QuiesceRequest drain;
  drain.header = harness.next_header();
  drain.instance = first.instance;
  drain.claim = sncf_test::claim_for(instance_of(*fabric, first.instance), *fabric);
  CONTRACT_ACCEPTED(fabric->request_quiesce(drain));
  CONTRACT_ACCEPTED(fabric->acquire_authority(acquisition(harness, instance_of(*fabric, first.instance))));
  RollbackRequest rollback;
  rollback.header = harness.next_header();
  rollback.instance = first.instance;
  rollback.claim = sncf_test::claim_for(instance_of(*fabric, first.instance), *fabric);
  CONTRACT_REFUSED(fabric->request_rollback(rollback), RefusedPendingAttemptLimit);
}

SNCF_TEST(a_repeated_acquisition_says_when_it_expires) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  const Activation granted = sncf_test::activate_new_instance(*fabric, harness, topology);
  auto repeated = fabric->acquire_authority(acquisition(harness, instance_of(*fabric, granted.instance)));
  CONTRACT_ACCEPTED(repeated);
  SNCF_CHECK(repeated.value().lease == granted.lease);
  SNCF_CHECK(repeated.value().expires_at.value() > harness.clock().now().value());
}

SNCF_TEST(a_withdrawn_instance_stays_withdrawn) {
  Harness harness;
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  const Activation granted = sncf_test::activate_new_instance(*fabric, harness, topology);
  CONTRACT_ACCEPTED(fabric->request_withdraw(
      withdrawal(harness, *fabric, instance_of(*fabric, granted.instance))));
  CONTRACT_ACCEPTED(fabric->report_effect(
      effect(harness, instance_of(*fabric, granted.instance), EffectOutcome::Removed)));
  RegisterDeviceRequest device;
  device.header = harness.next_header();
  device.smartnic = topology.smartnic;
  device.model = topology.model;
  device.incarnation = DeviceIncarnation::from_value(2);
  device.serial = "serial-0001";
  device.port = topology.port;
  CONTRACT_ACCEPTED(fabric->register_device(device));
  SNCF_CHECK(instance_of(*fabric, granted.instance).lifecycle == LifecycleState::Withdrawn);
}

SNCF_TEST(a_removed_lease_is_counted_once) {
  FabricConfig config;
  config.max_leases = 1;
  Harness harness(config);
  auto fabric = require(harness.open());
  const Topology topology = sncf_test::build_topology(*fabric, harness);
  const Activation first = sncf_test::activate_new_instance(*fabric, harness, topology);
  ReleaseAuthorityRequest release;
  release.header = harness.next_header();
  release.instance = first.instance;
  release.lease = first.lease;
  release.token = first.token;
  CONTRACT_ACCEPTED(fabric->release_authority(release));
  CONTRACT_ACCEPTED(fabric->activate(activation(harness, topology, port(2))));
  SNCF_CHECK_EQ(fabric->counters().lease_evictions, 1U);
}

}  // namespace
