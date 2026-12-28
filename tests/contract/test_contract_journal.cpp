// The store: what is on disk, who may write it, and what survives damage.
// Copyright 2026 Summon Software Labs.
#include "contract.hpp"

namespace {

using namespace contract;

Value record_of(std::uint64_t sequence, Value body = Value::object({})) {
  JournalRecord record;
  record.sequence = RecordSequence::from_value(sequence);
  record.kind = RecordKind::LifecycleChanged;
  record.epoch = CoordinatorEpoch::from_value(1);
  record.subject = "smartnic:" + std::to_string(sequence);
  record.body = std::move(body);
  return record.to_value();
}

std::unique_ptr<Journal> open_journal(const std::filesystem::path& directory) {
  Journal::Options options;
  options.directory = directory;
  options.sync_on_commit = false;
  auto journal = Journal::open(options);
  CONTRACT_ACCEPTED(journal);
  return std::move(journal.value());
}

Result<std::unique_ptr<Fabric>> open_read_only(const std::filesystem::path& directory) {
  Fabric::Options options;
  options.store_directory = directory;
  options.read_only = true;
  return Fabric::open(std::move(options));
}

std::size_t smartnics(const Fabric& fabric) {
  const Value state = fabric.export_value();
  return state.find("durable")->find("smartnics")->as_array().size();
}

SNCF_TEST(a_read_only_open_cuts_nothing) {
  Harness harness;
  { sncf_test::build_topology(*require(harness.open()), harness); }
  // A live coordinator is in the middle of an append and of a snapshot.
  const auto journal = journal_path(harness.store());
  const std::string unfinished = read_file(journal) + std::string("\x40\x00\x00\x00half", 8);
  write_file(journal, unfinished);
  write_file(harness.store() / "snapshot.tmp", "half a snapshot");
  CONTRACT_ACCEPTED(open_read_only(harness.store()));
  SNCF_CHECK_EQ(read_file(journal).size(), unfinished.size());
  SNCF_CHECK(std::filesystem::exists(harness.store() / "snapshot.tmp"));
}

SNCF_TEST(a_read_only_open_creates_no_store) {
  TempDir directory;
  const auto missing = directory.path() / "missing";
  SNCF_CHECK(!open_read_only(missing).ok());
  SNCF_CHECK(!std::filesystem::exists(missing));
}

SNCF_TEST(a_store_has_one_coordinator) {
  Harness harness;
  auto first = require(harness.open());
  const Topology topology = sncf_test::build_topology(*first, harness);
  CONTRACT_REFUSED(harness.open_with_system_clock(), RefusedJournalUnavailable);
  CONTRACT_ACCEPTED(first->submit_observation(observation(harness, topology, true, harness.clock().now())));
  first.reset();
  require(harness.reopen());
}

SNCF_TEST(a_damaged_length_is_no_torn_tail) {
  TempDir directory;
  {
    auto journal = open_journal(directory.path());
    for (std::uint64_t sequence = 1; sequence <= 3; ++sequence) {
      CONTRACT_ACCEPTED(journal->append(record_of(sequence)));
    }
  }
  const auto path = journal_path(directory.path());
  std::string bytes = read_file(path);
  bytes[24U + 1U] = '\x7f';  // the length of the first record, far past the end
  write_file(path, bytes);
  auto journal = open_journal(directory.path());
  SNCF_CHECK(journal->report().disposition == RecoveryDisposition::CorruptRefused);
  SNCF_CHECK_EQ(read_file(path).size(), bytes.size());
}

SNCF_TEST(a_rejected_snapshot_leaves_the_whole_journal_to_replay) {
  Harness harness;
  {
    auto fabric = require(harness.open());
    sncf_test::build_topology(*fabric, harness);
    // A crash after the snapshot is in place, before the journal is rewritten.
    const std::string journal = read_file(journal_path(harness.store()));
    CONTRACT_ACCEPTED(fabric->compact());
    fabric.reset();
    write_file(journal_path(harness.store()), journal);
  }
  std::string snapshot = read_file(snapshot_path(harness.store()));
  snapshot[snapshot.size() - 2U] = static_cast<char>(snapshot[snapshot.size() - 2U] ^ 0x11);
  write_file(snapshot_path(harness.store()), snapshot);
  SNCF_CHECK_EQ(smartnics(*require(harness.reopen())), 1U);
  SNCF_CHECK_EQ(smartnics(*require(harness.reopen())), 1U);
}

SNCF_TEST(a_snapshot_past_the_end_of_the_journal_is_continued) {
  Harness harness;
  {
    auto fabric = require(harness.open());
    sncf_test::build_topology(*fabric, harness);
    const std::string journal = read_file(journal_path(harness.store()));
    CONTRACT_ACCEPTED(fabric->compact());
    fabric.reset();
    // The interrupted compaction left the old journal, and its tail is torn.
    write_file(journal_path(harness.store()), journal.substr(0, journal.size() - 5U));
  }
  require(harness.reopen());
  SNCF_CHECK_EQ(smartnics(*require(harness.reopen())), 1U);
}

SNCF_TEST(a_snapshot_header_has_to_match_its_document) {
  Harness harness;
  {
    auto fabric = require(harness.open());
    const Topology topology = sncf_test::build_topology(*fabric, harness);
    CONTRACT_ACCEPTED(fabric->compact());
    sncf_test::activate_new_instance(*fabric, harness, topology);
  }
  // The header now claims to cover the activation as well.
  std::string snapshot = read_file(snapshot_path(harness.store()));
  snapshot[16] = static_cast<char>(snapshot[16] + 1);
  write_file(snapshot_path(harness.store()), snapshot);
  SNCF_CHECK(!harness.reopen().ok());
}

SNCF_TEST(a_record_that_cannot_be_read_back_is_refused) {
  Harness harness;
  {
    auto fabric = require(harness.open());
    const Topology topology = sncf_test::build_topology(*fabric, harness);
    const Activation granted = sncf_test::activate_new_instance(*fabric, harness, topology);
    EffectReportRequest report = effect(harness, instance_of(*fabric, granted.instance), EffectOutcome::Applied);
    report.detail = std::string(100U * 1024U, 'x');
    SNCF_CHECK(!fabric->report_effect(report).ok());
    report.header = harness.next_header();
    report.detail = "\xff\xfe";
    SNCF_CHECK(!fabric->report_effect(report).ok());
  }
  require(harness.reopen());
}

SNCF_TEST(a_full_journal_can_be_opened_again) {
  FabricConfig config;
  config.max_journal_records = 12;
  Harness harness(config);
  {
    auto fabric = require(harness.open());
    const Topology topology = sncf_test::build_topology(*fabric, harness);
    ReasonCode last = ReasonCode::Accepted;
    for (int round = 0; round < 12 && last == ReasonCode::Accepted; ++round) {
      last = fabric->submit_observation(observation(harness, topology, true, harness.clock().now())).code();
    }
    SNCF_CHECK(last == ReasonCode::RefusedStoreFull);
  }
  SNCF_CHECK_EQ(smartnics(*require(harness.reopen())), 1U);
}

SNCF_TEST(a_quiet_restart_records_nothing_twice) {
  Harness harness;
  { sncf_test::build_topology(*require(harness.open()), harness); }
  require(harness.reopen());
  // The evidence is pending since the first restart; only the epoch is new.
  SNCF_CHECK_EQ(require(harness.reopen())->counters().journal_records_appended, 1U);
}

SNCF_TEST(an_unknown_patch_is_never_skipped) {
  Harness harness;
  std::uint64_t next = 0;
  {
    auto fabric = require(harness.open());
    sncf_test::build_topology(*fabric, harness);
  }
  {
    auto journal = open_journal(harness.store());
    next = journal->next_sequence().value();
    CONTRACT_ACCEPTED(journal->append(record_of(next, Value::object({{"mystery", Value::uint_value(1)}}))));
  }
  SNCF_CHECK(!harness.reopen().ok());
}

SNCF_TEST(every_scope_that_was_fenced_fits_the_snapshot) {
  FabricConfig config;
  config.max_leases = 1;
  Harness harness(config);
  {
    auto fabric = require(harness.open());
    Topology topology = sncf_test::build_topology(*fabric, harness);
    RegisterSmartNicRequest smartnic;
    smartnic.header = harness.next_header();
    smartnic.label = "nic-wide";
    smartnic.port_count = 100;
    auto registered = fabric->register_smartnic(smartnic);
    CONTRACT_ACCEPTED(registered);
    topology.smartnic = registered.value().id;
    RegisterDeviceRequest device;
    device.header = harness.next_header();
    device.smartnic = topology.smartnic;
    device.model = topology.model;
    device.incarnation = topology.incarnation;
    device.serial = "serial-wide";
    device.port = port(1);
    auto added = fabric->register_device(device);
    CONTRACT_ACCEPTED(added);
    topology.device = added.value().id;
    refresh(*fabric, harness, topology);
    for (std::uint16_t index = 1; index <= 70; ++index) {
      auto granted = fabric->activate(activation(harness, topology, port(index)));
      CONTRACT_ACCEPTED(granted);
      ReleaseAuthorityRequest release;
      release.header = harness.next_header();
      release.instance = granted.value().instance;
      release.lease = granted.value().lease;
      release.token = granted.value().token;
      CONTRACT_ACCEPTED(fabric->release_authority(release));
    }
    CONTRACT_ACCEPTED(fabric->compact());
  }
  require(harness.reopen());
}

SNCF_TEST(a_store_directory_may_have_any_name) {
  TempDir directory;
  Fabric::Options options;
  options.store_directory = directory.path() / std::filesystem::path(u8"\u7db2\u5361");
  CONTRACT_ACCEPTED(Fabric::open(options));
  CONTRACT_ACCEPTED(Fabric::open(options));
}

SNCF_TEST(a_ring_without_room_keeps_nothing) {
  FabricConfig config;
  config.max_events = 0;
  config.max_history = 0;
  Harness harness(config);
  auto fabric = require(harness.open());
  sncf_test::build_topology(*fabric, harness);
  SNCF_CHECK(fabric->events().empty());
  SNCF_CHECK(fabric->history().empty());
  SNCF_CHECK(fabric->counters().events_evicted > 0U);
}

}  // namespace
