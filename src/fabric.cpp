// Coordinator lifecycle: durable open, replay, conservative recovery, commit and
// canonical export. Operation decisions live in fabric_ops.cpp; both halves share
// one state machine through Impl::apply.
// Copyright 2026 Summon Software Labs.
#include "fabric_impl.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <system_error>
#include <thread>

#include "sncf/version.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace sncf {
namespace {

constexpr std::size_t kMaxEventDetailBytes = 256U;

std::string clamp_text(std::string text) {
  // System messages come in the encoding of the system; an export is UTF-8.
  if (!is_valid_utf8(text)) {
    std::replace_if(
        text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80U; }, '?');
  }
  if (text.size() > kMaxEventDetailBytes) {
    std::size_t end = kMaxEventDetailBytes;
    while (end > 0U && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) {
      --end;
    }
    text.resize(end);
  }
  return text;
}

template <class Record>
void upsert_sorted(std::vector<Record>& items, Record record, auto key) {
  const auto id = key(record);
  const auto it = std::lower_bound(items.begin(), items.end(), id,
                                   [&key](const Record& item, const auto& value) { return key(item) < value; });
  if (it != items.end() && key(*it) == id) {
    *it = std::move(record);
    return;
  }
  items.insert(it, std::move(record));
}

constexpr std::string_view kSubjectSep = ":";

}  // namespace

Result<void> StoreOwner::acquire(const std::filesystem::path& directory) noexcept {
  std::error_code error;
  std::filesystem::create_directories(directory, error);
  if (error) {
    return Status(ReasonCode::RefusedJournalUnavailable, "store directory could not be created");
  }
  const std::filesystem::path path = directory / "owner.lock";
#if defined(_WIN32)
  // A predecessor that is just ending holds the file for a moment only; a
  // running coordinator holds it for good.
  for (int attempt = 0;; ++attempt) {
    const HANDLE handle = ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
      handle_ = reinterpret_cast<std::intptr_t>(handle);
      return {};
    }
    const DWORD code = ::GetLastError();
    if ((code != ERROR_SHARING_VIOLATION && code != ERROR_ACCESS_DENIED) || attempt >= 10) {
      return Status(ReasonCode::RefusedJournalUnavailable, "the store is owned by another coordinator");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
#else
  const int descriptor = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (descriptor < 0) {
    return Status(ReasonCode::RefusedJournalUnavailable, "the store owner file could not be opened");
  }
  if (::flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
    (void)::close(descriptor);
    return Status(ReasonCode::RefusedJournalUnavailable, "the store is owned by another coordinator");
  }
  handle_ = descriptor;
  return {};
#endif
}

void StoreOwner::release() noexcept {
  if (handle_ == -1) {
    return;
  }
#if defined(_WIN32)
  (void)::CloseHandle(reinterpret_cast<HANDLE>(handle_));
#else
  (void)::close(static_cast<int>(handle_));
#endif
  handle_ = -1;
}

std::string subject_of(FunctionInstanceId id) { return "instance:" + std::to_string(id.value()); }
std::string subject_of(DeviceId id) { return "device:" + std::to_string(id.value()); }
std::string subject_of(SmartNicId id) { return "smartnic:" + std::to_string(id.value()); }
std::string subject_of(FunctionPackageId id) { return "package:" + std::to_string(id.value()); }
std::string subject_of(LeaseId id) { return "lease:" + std::to_string(id.value()); }

bool subject_has_prefix(std::string_view subject, std::string_view prefix) noexcept {
  return subject.size() > prefix.size() && subject.compare(0, prefix.size(), prefix) == 0 &&
         subject[prefix.size()] == kSubjectSep[0];
}

std::optional<std::uint64_t> parse_subject_id(std::string_view subject) noexcept {
  const auto position = subject.find(kSubjectSep);
  if (position == std::string_view::npos || position + 1U >= subject.size()) {
    return std::nullopt;
  }
  std::uint64_t value = 0;
  for (std::size_t i = position + 1U; i < subject.size(); ++i) {
    const char c = subject[i];
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    std::uint64_t scaled = 0;
    if (!mul_checked<std::uint64_t>(value, 10U, scaled)) {
      return std::nullopt;
    }
    std::uint64_t summed = 0;
    if (!add_checked<std::uint64_t>(scaled, static_cast<std::uint64_t>(c - '0'), summed)) {
      return std::nullopt;
    }
    value = summed;
  }
  return value;
}

/// Encodes durable fencing high-water marks as an applyable patch.
Value::array_type fencing_entries(const std::vector<ExclusiveScope>& scopes, const FencingLedger& ledger) {
  Value::array_type entries;
  entries.reserve(scopes.size());
  for (const auto& scope : scopes) {
    entries.push_back(Value::object({
        {"device", Value::uint_value(scope.device.value())},
        {"port", Value::uint_value(scope.port.value())},
        {"smartnic", Value::uint_value(scope.smartnic.value())},
        {"token", Value::uint_value(ledger.high_water(scope).value())},
    }));
  }
  return entries;
}

Value allocator_value(const FabricState& state) {
  return Value::object({
      {"next_device", Value::uint_value(state.next_device)},
      {"next_evidence", Value::uint_value(state.next_evidence)},
      {"next_instance", Value::uint_value(state.next_instance)},
      {"next_lease", Value::uint_value(state.next_lease)},
      {"next_package", Value::uint_value(state.next_package)},
      {"next_smartnic", Value::uint_value(state.next_smartnic)},
  });
}

Value::object_type allocator_advanced(const FabricState& state, std::string_view key, std::uint64_t value) {
  Value::object_type fields = allocator_value(state).as_object();
  for (auto& field : fields) {
    if (field.first == key) {
      field.second = Value::uint_value(value);
    }
  }
  return fields;
}

Result<void> apply_allocator(const Value& value, FabricState& state) noexcept {
  if (!value.is_object()) {
    return Status(ReasonCode::RefusedMalformedInput, "allocator snapshot must be an object");
  }
  auto device = field_uint(value, "next_device");
  SNCF_TRY(device);
  auto evidence = field_uint(value, "next_evidence");
  SNCF_TRY(evidence);
  auto instance = field_uint(value, "next_instance");
  SNCF_TRY(instance);
  auto lease = field_uint(value, "next_lease");
  SNCF_TRY(lease);
  auto package = field_uint(value, "next_package");
  SNCF_TRY(package);
  auto smartnic = field_uint(value, "next_smartnic");
  SNCF_TRY(smartnic);
  if (device.value() == 0U || evidence.value() == 0U || instance.value() == 0U || lease.value() == 0U ||
      package.value() == 0U || smartnic.value() == 0U) {
    return Status(ReasonCode::RefusedNilIdentity, "allocator high-water marks must be non-zero");
  }
  state.next_device = device.value();
  state.next_evidence = evidence.value();
  state.next_instance = instance.value();
  state.next_lease = lease.value();
  state.next_package = package.value();
  state.next_smartnic = smartnic.value();
  return {};
}

Fabric::Impl::Impl(Fabric::Options options_in, std::unique_ptr<Journal> journal_in) noexcept
    : options(std::move(options_in)), journal(std::move(journal_in)) {
  // The injected clock is the runtime's only notion of time; when none is
  // supplied the wall clock is used. Reading it from the stored options matters:
  // getting this wrong silently changes every freshness decision.
  clock = options.clock ? options.clock : std::make_shared<SystemClock>();
  state.next_event = 1;
  recovery = journal->report();
}

TimestampNs Fabric::Impl::now() const noexcept { return clock->now(); }

void Fabric::Impl::emit_event(ReasonCode reason, std::string subject, std::string detail) noexcept {
  FabricEvent event;
  event.sequence = EventSequence::from_value(state.next_event);
  if (state.next_event < (std::numeric_limits<std::uint64_t>::max)()) {
    ++state.next_event;
  }
  event.at = now();
  event.reason = reason;
  event.subject = std::move(subject);
  event.detail = clamp_text(std::move(detail));
  if (state.events.size() >= options.config.max_events) {
    ++state.counters.events_evicted;
    if (state.events.empty()) {
      ++state.counters.events_emitted;
      return;
    }
    state.events.erase(state.events.begin());
  }
  state.events.push_back(std::move(event));
  ++state.counters.events_emitted;
}

void Fabric::Impl::record_reason(ReasonCode reason) noexcept { state.reasons.record(reason); }

void Fabric::Impl::remember_decision(const Explanation& explanation) noexcept {
  last_decision = explanation;
  has_last_decision = true;
}

Explanation Fabric::Impl::make_explanation(const Decision& decision, std::string operation, TimestampNs at,
                                           CoordinatorEpoch epoch) const {
  Explanation explanation;
  explanation.operation = std::move(operation);
  explanation.subject = decision.subject;
  explanation.accepted = decision.accept;
  explanation.primary_reason = decision.reason;
  explanation.factors = decision.factors;
  explanation.epoch = epoch;
  explanation.at = at;
  return explanation;
}

void Fabric::Impl::note_refusal(const Decision& decision, std::string_view operation) noexcept {
  remember_decision(make_explanation(decision, std::string(operation), now(), state.epoch));
  ++state.counters.commands_refused;
  record_reason(decision.reason);
  emit_event(decision.reason, decision.subject, decision.detail);
}

Result<RecordPatches> Fabric::Impl::decode_patches(const JournalRecord& record) const noexcept {
  const Value& body = record.body;
  if (!body.is_object()) {
    return Status(ReasonCode::RefusedMalformedInput, "record body must be an object");
  }
  RecordPatches patches;
  // Every key is a patch this build knows how to install, or the record is
  // refused: a skipped key would be a silently different state.
  for (const auto& field : body.as_object()) {
    const std::string_view key = field.first;
    const Value& value = field.second;
    const auto array_within = [&key, &value](std::size_t bound) -> Result<void> {
      if (!value.is_array()) {
        return Status(ReasonCode::RefusedMalformedInput, std::string(key) + " patch must be an array");
      }
      if (value.as_array().size() > bound) {
        return Status(ReasonCode::RefusedOversizedInput,
                      std::string(key) + " patch exceeds the configured bound");
      }
      return {};
    };
    if (key == "epoch" || key == "boot") {
      auto epoch = field_uint(body, "epoch");
      SNCF_TRY(epoch);
      auto boot = field_uint(body, "boot");
      SNCF_TRY(boot);
      if (epoch.value() == 0U) {
        return Status(ReasonCode::RefusedNilIdentity, "coordinator epoch must be non-zero");
      }
      patches.has_epoch = true;
      patches.epoch = CoordinatorEpoch::from_value(epoch.value());
      patches.boot = BootId::from_value(boot.value());
    } else if (key == "smartnic") {
      auto decoded = smartnic_from_value(value);
      SNCF_TRY(decoded);
      patches.smartnic = std::move(decoded.value());
    } else if (key == "device") {
      auto decoded = device_from_value(value);
      SNCF_TRY(decoded);
      patches.device = std::move(decoded.value());
    } else if (key == "package") {
      auto decoded = package_from_value(value);
      SNCF_TRY(decoded);
      patches.package = std::move(decoded.value());
    } else if (key == "evidence") {
      auto decoded = capability_evidence_from_value(value);
      SNCF_TRY(decoded);
      patches.evidence = std::move(decoded.value());
    } else if (key == "observation") {
      auto decoded = observation_from_value(value);
      SNCF_TRY(decoded);
      patches.observation = std::move(decoded.value());
    } else if (key == "lease") {
      auto decoded = lease_from_value(value);
      SNCF_TRY(decoded);
      patches.leases.push_back(decoded.value());
    } else if (key == "leases") {
      SNCF_TRY(array_within(options.config.max_leases));
      for (const auto& entry : value.as_array()) {
        auto decoded = lease_from_value(entry);
        SNCF_TRY(decoded);
        patches.leases.push_back(decoded.value());
      }
    } else if (key == "leases_removed") {
      SNCF_TRY(array_within(options.config.max_leases));
      for (const auto& entry : value.as_array()) {
        if (!entry.is_uint()) {
          return Status(ReasonCode::RefusedMalformedInput, "a removed lease identity must be an integer");
        }
        patches.leases_removed.push_back(LeaseId::from_value(entry.as_uint()));
      }
    } else if (key == "instance") {
      auto decoded = instance_from_value(value);
      SNCF_TRY(decoded);
      patches.instances.push_back(std::move(decoded.value()));
    } else if (key == "instances") {
      SNCF_TRY(array_within(options.config.max_instances));
      for (const auto& entry : value.as_array()) {
        auto decoded = instance_from_value(entry);
        SNCF_TRY(decoded);
        patches.instances.push_back(std::move(decoded.value()));
      }
    } else if (key == "fencing") {
      SNCF_TRY(array_within(max_fencing_entries(options.config)));
      for (const auto& entry : value.as_array()) {
        if (!entry.is_object()) {
          return Status(ReasonCode::RefusedMalformedInput, "fencing entry must be an object");
        }
        auto smartnic = field_uint(entry, "smartnic");
        SNCF_TRY(smartnic);
        auto device = field_uint(entry, "device");
        SNCF_TRY(device);
        auto port = field_uint(entry, "port");
        SNCF_TRY(port);
        auto token = field_uint(entry, "token");
        SNCF_TRY(token);
        const auto port16 = narrow_checked<std::uint16_t>(port.value());
        if (!port16.has_value()) {
          return Status(ReasonCode::RefusedArithmeticOverflow, "fencing port exceeds 16 bits");
        }
        const ExclusiveScope scope{SmartNicId::from_value(smartnic.value()),
                                   DeviceId::from_value(device.value()), PortId::from_value(*port16)};
        if (!scope.valid() || token.value() == 0U) {
          return Status(ReasonCode::RefusedNilIdentity, "fencing entry must name a real scope and token");
        }
        patches.fencing.emplace_back(scope, FencingToken::from_value(token.value()));
      }
    } else if (key == "alloc") {
      FabricState probe;
      SNCF_TRY(apply_allocator(value, probe));
      patches.alloc = value;
    } else {
      return Status(ReasonCode::RefusedUnknownField,
                    "record body carries an unknown patch: " + std::string(key));
    }
  }
  return patches;
}

void Fabric::Impl::install(const JournalRecord& record, RecordPatches patches) noexcept {
  if (patches.has_epoch) {
    state.epoch = patches.epoch;
    state.boot = patches.boot;
  }
  if (patches.smartnic.has_value()) {
    upsert_sorted(state.smartnics, std::move(*patches.smartnic), [](const SmartNicRecord& r) { return r.id; });
  }
  if (patches.device.has_value()) {
    upsert_sorted(state.devices, std::move(*patches.device), [](const DeviceRecord& r) { return r.id; });
  }
  if (patches.package.has_value()) {
    upsert_sorted(state.packages, std::move(*patches.package), [](const PackageRecord& r) { return r.id; });
  }
  if (patches.evidence.has_value()) {
    upsert_sorted(state.capability_evidence, std::move(*patches.evidence),
                  [](const CapabilityEvidenceRecord& r) { return r.evidence.device; });
  }
  if (patches.observation.has_value()) {
    upsert_sorted(state.observations, std::move(*patches.observation),
                  [](const ObservationRecord& r) { return r.evidence.device; });
  }
  for (const auto doomed : patches.leases_removed) {
    const auto it = std::lower_bound(state.leases.begin(), state.leases.end(), doomed,
                                     [](const Lease& l, LeaseId key) { return l.id < key; });
    if (it != state.leases.end() && it->id == doomed) {
      state.leases.erase(it);
      ++state.counters.lease_evictions;
    }
  }
  for (const auto& lease : patches.leases) {
    upsert_sorted(state.leases, lease, [](const Lease& l) { return l.id; });
  }
  for (auto& instance : patches.instances) {
    // The policy generation is supplied with each request; the newest one that
    // was acted on is the one in force.
    if (instance.policy_generation.value() > state.policy_generation.value()) {
      state.policy_generation = instance.policy_generation;
    }
    upsert_sorted(state.instances, std::move(instance), [](const InstanceRecord& r) { return r.id; });
  }
  for (const auto& entry : patches.fencing) {
    state.fencing.observe(entry.first, entry.second);
  }
  if (patches.alloc.is_object()) {
    static_cast<void>(apply_allocator(patches.alloc, state));  // checked by decode_patches
  }
  if (record.command.valid()) {
    push_dedupe(record);
  }
  push_history(record);
  state.last_sequence = record.sequence;
}

Result<void> Fabric::Impl::apply(const JournalRecord& record) noexcept {
  if (state.last_sequence.value() != 0U && record.sequence.value() <= state.last_sequence.value()) {
    return Status(ReasonCode::RefusedReplayedRecord, "record sequence is not greater than the last applied");
  }
  auto patches = decode_patches(record);
  SNCF_TRY(patches);
  install(record, std::move(patches.value()));
  return {};
}

std::optional<CommandId> Fabric::Impl::dedupe_floor_for(PrincipalId principal) const noexcept {
  const auto it = std::lower_bound(state.dedupe_floor.begin(), state.dedupe_floor.end(), principal,
                                   [](const auto& entry, PrincipalId key) { return entry.first < key; });
  if (it != state.dedupe_floor.end() && it->first == principal) {
    return it->second;
  }
  // Floors that had to give way live on in the entry of the nil principal.
  if (!state.dedupe_floor.empty() && state.dedupe_floor.front().first.is_nil()) {
    return state.dedupe_floor.front().second;
  }
  return std::nullopt;
}

void Fabric::Impl::raise_dedupe_floor(PrincipalId principal, CommandId command) noexcept {
  const auto it = std::lower_bound(state.dedupe_floor.begin(), state.dedupe_floor.end(), principal,
                                   [](const auto& entry, PrincipalId key) { return entry.first < key; });
  if (it != state.dedupe_floor.end() && it->first == principal) {
    if (command > it->second) {
      it->second = command;
    }
  } else {
    state.dedupe_floor.insert(it, {principal, command});
  }
  // The floor table is bounded like every other table; losing the oldest
  // principal's floor is accounted for rather than silent.
  // A full table folds its floors together instead of forgetting one: a replay
  // may be refused where it was not needed, but it is never executed again.
  while (state.dedupe_floor.size() > options.config.max_dedupe_entries && state.dedupe_floor.size() > 1U) {
    if (!state.dedupe_floor.front().first.is_nil()) {
      state.dedupe_floor.insert(state.dedupe_floor.begin(), {PrincipalId{}, CommandId{}});
    }
    const auto folded = state.dedupe_floor.begin() + 1;
    if (folded->second > state.dedupe_floor.front().second) {
      state.dedupe_floor.front().second = folded->second;
    }
    state.dedupe_floor.erase(folded);
    ++state.counters.dedupe_floor_evictions;
  }
}

void Fabric::Impl::push_dedupe(const JournalRecord& record) noexcept {
  const auto same = [&record](const DedupeEntry& entry) {
    return entry.command == record.command && entry.principal == record.principal;
  };
  state.dedupe.erase(std::remove_if(state.dedupe.begin(), state.dedupe.end(), same), state.dedupe.end());
  DedupeEntry entry;
  entry.command = record.command;
  entry.principal = record.principal;
  entry.outcome = record.outcome;
  entry.subject = record.subject;
  entry.sequence = record.sequence;
  entry.kind = std::string(record_kind_name(record.kind));
  if (record.kind == RecordKind::InstanceCreated || record.kind == RecordKind::InstanceReplaced ||
      record.kind == RecordKind::AttemptDispatched) {
    if (const Value* instance = record.body.find("instance"); instance != nullptr) {
      const auto attempt = field_uint(*instance, "current_attempt");
      const auto narrowed = attempt.ok() ? narrow_checked<std::uint32_t>(attempt.value()) : std::nullopt;
      entry.attempt = AttemptId::from_value(narrowed.value_or(0U));
    }
  }
  state.dedupe.push_back(std::move(entry));
  while (state.dedupe.size() > options.config.max_dedupe_entries && !state.dedupe.empty()) {
    // Remember how far the window has slid for this principal, so a later
    // redelivery of the evicted command is refused instead of re-executed.
    raise_dedupe_floor(state.dedupe.front().principal, state.dedupe.front().command);
    state.dedupe.erase(state.dedupe.begin());
    ++state.counters.dedupe_evictions;
  }
  state.counters.dedupe_entries = state.dedupe.size();
}

void Fabric::Impl::push_history(const JournalRecord& record) noexcept {
  FabricEvent event;
  event.sequence = EventSequence::from_value(record.sequence.value());
  event.at = record.at;
  event.reason = record.outcome;
  event.subject = record.subject;
  event.detail = std::string(record_kind_name(record.kind));
  if (state.history.size() >= options.config.max_history) {
    ++state.counters.history_evictions;
    if (state.history.empty()) {
      return;
    }
    state.history.erase(state.history.begin());
  }
  state.history.push_back(std::move(event));
  state.counters.history_entries = state.history.size();
}

Fabric::Impl::DedupeState Fabric::Impl::dedupe_state(const CommandHeader& header,
                                                     DedupeEntry& answer) const noexcept {
  for (auto it = state.dedupe.rbegin(); it != state.dedupe.rend(); ++it) {
    if (it->command == header.command && it->principal == header.principal) {
      answer = *it;
      return DedupeState::Replay;
    }
  }
  const auto floor = dedupe_floor_for(header.principal);
  if (floor.has_value() && header.command.value() <= floor->value()) {
    return DedupeState::BelowFloor;
  }
  return DedupeState::New;
}

Result<RecordSequence> Fabric::Impl::commit(const Decision& decision, const CommandHeader& header,
                                            ReasonCode outcome, std::string_view operation) noexcept {
  JournalRecord record;
  std::uint64_t next_sequence = 0;
  if (!add_checked<std::uint64_t>(state.last_sequence.value(), 1U, next_sequence)) {
    return Status(ReasonCode::RefusedArithmeticOverflow, "journal sequence exhausted");
  }
  record.sequence = RecordSequence::from_value(next_sequence);
  record.kind = decision.kind;
  record.command = header.command;
  record.principal = header.principal;
  record.epoch = state.epoch;
  record.at = now();
  record.outcome = outcome;
  record.subject = decision.subject;

  // Allocator high-water marks are merged into exactly one patch. Two
  // allocations in a single command must never collide in the canonical object
  // encoding, which would silently drop one of them.
  Value::object_type fields = decision.body;
  Value::object_type allocator = allocator_value(state).as_object();
  for (const auto& override_entry : decision.allocator_overrides) {
    bool replaced = false;
    for (auto& field : allocator) {
      if (field.first == override_entry.first) {
        field.second = Value::uint_value(override_entry.second);
        replaced = true;
      }
    }
    if (!replaced) {
      allocator.emplace_back(override_entry.first, Value::uint_value(override_entry.second));
    }
  }
  fields.emplace_back("alloc", Value::object(std::move(allocator)));
  record.body = Value::object(std::move(fields));

  // What replay would refuse is refused here, before it is durable.
  auto patches = decode_patches(record);
  Result<void> appended = patches.ok() ? journal->append(record.to_value()) : Result<void>(patches.status());
  if (!appended.ok()) {
    ++state.counters.commands_refused;
    record_reason(appended.code());
    emit_event(appended.code(), decision.subject, appended.status().detail());
    return appended.status();
  }
  install(record, std::move(patches.value()));

  ++state.counters.journal_records_appended;
  state.counters.journal_bytes_retained = journal->bytes();
  state.counters.journal_max_records =
      (std::max)(state.counters.journal_max_records, journal->record_count());
  // The decision is durable, so it may now be accounted and published.
  ++state.counters.commands_accepted;
  remember_decision(make_explanation(decision, std::string(operation), record.at, state.epoch));
  record_reason(decision.reason);
  emit_event(decision.reason, decision.subject, decision.detail);
  return record.sequence;
}

Result<void> Fabric::Impl::load_snapshot_state() noexcept {
  auto document = journal->load_snapshot();
  SNCF_TRY(document);
  SNCF_TRY(state_from_value(document.value(), state, options.config));
  // The header has no checksum of its own; the document says what it covers.
  if (state.last_sequence.value() != journal->report().snapshot_sequence) {
    return Status(ReasonCode::RefusedSnapshotCorrupt, "snapshot header and document cover different sequences");
  }
  state.next_event = 1;
  recovery.resumed_from_snapshot = true;
  recovery.snapshot_sequence = journal->report().snapshot_sequence;
  return {};
}

Result<void> Fabric::Impl::replay() noexcept {
  std::uint64_t applied = 0;
  // Without a usable snapshot the records it covered are the only history.
  std::vector<const std::vector<JournalRecord>*> parts;
  if (!recovery.resumed_from_snapshot) {
    parts.push_back(&journal->covered());
  }
  parts.push_back(&journal->recovered());
  for (const auto* part : parts) {
    for (const auto& record : *part) {
      auto result = apply(record);
      if (!result.ok()) {
        recovery.disposition = RecoveryDisposition::CorruptRefused;
        recovery.reason = result.code();
        recovery.detail = "replay refused a durable record: " + result.status().detail();
        return result.status();
      }
      ++applied;
    }
  }
  recovery.records_recovered = applied;
  state.counters.journal_records_replayed = applied;
  return {};
}

Result<void> Fabric::Impl::conservative_recovery() noexcept {
  const auto write_recovery = [this](RecordKind kind, std::string subject, Value::object_type body,
                                     ReasonCode outcome) -> Result<void> {
    JournalRecord record;
    std::uint64_t next_sequence = 0;
    if (!add_checked<std::uint64_t>(state.last_sequence.value(), 1U, next_sequence)) {
      return Status(ReasonCode::RefusedArithmeticOverflow, "journal sequence exhausted");
    }
    record.sequence = RecordSequence::from_value(next_sequence);
    record.kind = kind;
    record.command = CommandId{};
    record.principal = PrincipalId{};
    record.epoch = state.epoch;
    record.at = now();
    record.outcome = outcome;
    record.subject = std::move(subject);
    body.emplace_back("alloc", allocator_value(state));
    record.body = Value::object(std::move(body));
    // A full journal refuses commands until it is compacted, and only an open
    // store can be.
    if (journal->needs_compaction()) {
      SNCF_TRY(compact_locked());
    }
    auto appended = journal->append(record.to_value());
    if (!appended.ok()) {
      return appended.status();
    }
    auto applied = apply(record);
    if (!applied.ok()) {
      return applied.status();
    }
    ++state.counters.journal_records_appended;
    return {};
  };

  // Advance the coordinator epoch and boot identity. Every authority token
  // issued by a previous incarnation is fenced by the marks that follow.
  std::uint64_t next_epoch = 0;
  std::uint64_t next_boot = 0;
  if (!add_checked<std::uint64_t>(state.epoch.value(), 1U, next_epoch) ||
      !add_checked<std::uint64_t>(state.boot.value(), 1U, next_boot)) {
    recovery.disposition = RecoveryDisposition::CorruptRefused;
    recovery.reason = ReasonCode::RefusedArithmeticOverflow;
    recovery.detail = "coordinator epoch or boot identity is exhausted";
    return Status(ReasonCode::RefusedArithmeticOverflow, recovery.detail);
  }
  {
    Value::object_type body;
    body.emplace_back("boot", Value::uint_value(next_boot));
    body.emplace_back("epoch", Value::uint_value(next_epoch));
    SNCF_TRY(write_recovery(RecordKind::EpochAdvanced, "coordinator", std::move(body), ReasonCode::Accepted));
  }

  // Every lease that was live is superseded. Nothing survives a restart as
  // usable authority.
  const std::vector<LeaseId> live_leases = [this] {
    std::vector<LeaseId> ids;
    for (const auto& lease : state.leases) {
      if (!lease.revoked) {
        ids.push_back(lease.id);
      }
    }
    return ids;
  }();
  for (const auto lease_id : live_leases) {
    const Lease* existing = state.find_lease(lease_id);
    if (existing == nullptr) {
      continue;
    }
    Lease revoked = *existing;
    revoked.revoked = true;
    Value::object_type body;
    body.emplace_back("lease", lease_to_value(revoked));
    SNCF_TRY(write_recovery(RecordKind::RecoverySupersededAuthority, subject_of(lease_id), std::move(body),
                            ReasonCode::RefusedStaleAuthority));
    ++state.counters.leases_revoked;
  }

  // Instances never keep granted authority across a restart, and an attempt
  // that was in flight becomes explicitly ambiguous rather than assumed.
  const std::vector<FunctionInstanceId> instance_ids = [this] {
    std::vector<FunctionInstanceId> ids;
    for (const auto& instance : state.instances) {
      const bool in_flight =
          std::any_of(instance.attempts.begin(), instance.attempts.end(), [](const AttemptRecord& attempt) {
            return attempt.phase == AttemptPhase::Staged || attempt.phase == AttemptPhase::Authorized ||
                   attempt.phase == AttemptPhase::Dispatched || attempt.phase == AttemptPhase::Acknowledged;
          });
      if (instance.authority == AuthorityState::Granted || in_flight || instance.lease.valid()) {
        ids.push_back(instance.id);
      }
    }
    return ids;
  }();
  for (const auto instance_id : instance_ids) {
    InstanceRecord* instance = state.find_instance(instance_id);
    if (instance == nullptr) {
      continue;
    }
    InstanceRecord updated = *instance;
    if (updated.authority == AuthorityState::Granted) {
      updated.authority = AuthorityState::Superseded;
    }
    for (auto& attempt : updated.attempts) {
      const bool in_flight = attempt.phase == AttemptPhase::Staged || attempt.phase == AttemptPhase::Authorized ||
                             attempt.phase == AttemptPhase::Dispatched ||
                             attempt.phase == AttemptPhase::Acknowledged;
      if (in_flight) {
        attempt.phase = AttemptPhase::Ambiguous;
        attempt.terminal_reason = ReasonCode::RefusedAmbiguousPendingReverification;
        updated.pending_intent_ambiguous = true;
        updated.lifecycle = updated.lifecycle == LifecycleState::Unknown ? LifecycleState::Stale : updated.lifecycle;
        ++state.counters.attempts_ambiguous;
      }
    }
    updated.lease = LeaseId{};
    updated.updated_at = now();
    Value::object_type body;
    body.emplace_back("instance", instance_to_value(updated));
    SNCF_TRY(write_recovery(RecordKind::RecoveryAmbiguousAttempt, subject_of(instance_id), std::move(body),
                            ReasonCode::RefusedStaleAuthority));
  }

  // Persisted evidence never returns to Fresh by itself.
  const std::vector<DeviceId> device_ids = [this] {
    std::vector<DeviceId> ids;
    for (const auto& record : state.capability_evidence) {
      ids.push_back(record.evidence.device);
    }
    return ids;
  }();
  for (const auto device_id : device_ids) {
    const CapabilityEvidenceRecord* evidence = state.find_capability_evidence(device_id);
    const DeviceRecord* device = state.find_device(device_id);
    if (evidence == nullptr || device == nullptr) {
      continue;
    }
    CapabilityEvidenceRecord updated_evidence = *evidence;
    const Freshness refreshed = refresh_after_restart(evidence->evidence.envelope.freshness,
                                                      evidence->evidence.envelope.accepted_epoch, state.epoch);
    updated_evidence.evidence.envelope.freshness = refreshed;
    DeviceRecord updated_device = *device;
    updated_device.capability_freshness = refreshed;
    if (refreshed == Freshness::PendingReverification) {
      ++state.counters.evidence_left_pending_reverification;
    }
    if (refreshed == evidence->evidence.envelope.freshness && refreshed == device->capability_freshness) {
      continue;  // an earlier restart has said so already
    }
    Value::object_type body;
    body.emplace_back("device", device_to_value(updated_device));
    body.emplace_back("evidence", capability_evidence_to_value(updated_evidence));
    SNCF_TRY(write_recovery(RecordKind::RecoveryEvidencePendingReverification, subject_of(device_id),
                            std::move(body), ReasonCode::Accepted));
  }

  // Presence is liveness, and liveness never survives a coordinator restart.
  const std::vector<DeviceId> observed_devices = [this] {
    std::vector<DeviceId> ids;
    for (const auto& record : state.observations) {
      ids.push_back(record.evidence.device);
    }
    return ids;
  }();
  for (const auto device_id : observed_devices) {
    const ObservationRecord* observation = state.find_observation(device_id);
    const DeviceRecord* device = state.find_device(device_id);
    if (observation == nullptr || device == nullptr) {
      continue;
    }
    if (observation->evidence.envelope.freshness == Freshness::PendingReverification && !device->present) {
      continue;
    }
    ObservationRecord updated_observation = *observation;
    updated_observation.evidence.envelope.freshness = Freshness::PendingReverification;
    DeviceRecord updated_device = *device;
    updated_device.present = false;
    Value::object_type body;
    body.emplace_back("device", device_to_value(updated_device));
    body.emplace_back("observation", observation_to_value(updated_observation));
    SNCF_TRY(write_recovery(RecordKind::RecoveryObservationInvalidated, subject_of(device_id),
                            std::move(body), ReasonCode::Accepted));
  }

  // Fence every scope that could have carried authority. The marks are durable,
  // so a token minted before this restart can never be accepted after it.
  const std::vector<ExclusiveScope> scopes = [this] {
    std::vector<ExclusiveScope> found;
    for (const auto& lease : state.leases) {
      found.push_back(lease.scope);
    }
    for (const auto& entry : state.fencing.entries()) {
      found.push_back(entry.first);
    }
    for (const auto& instance : state.instances) {
      found.push_back(ExclusiveScope{instance.smartnic, instance.device, instance.port});
    }
    std::sort(found.begin(), found.end());
    found.erase(std::unique(found.begin(), found.end()), found.end());
    return found;
  }();
  for (const auto& scope : scopes) {
    if (!scope.valid()) {
      continue;
    }
    const auto next = state.fencing.advance(scope);
    if (!next.has_value()) {
      recovery.disposition = RecoveryDisposition::CorruptRefused;
      recovery.reason = ReasonCode::RefusedArithmeticOverflow;
      recovery.detail = "fencing token space is exhausted";
      return Status(ReasonCode::RefusedArithmeticOverflow, recovery.detail);
    }
    // The patch must use exactly the shape the applier understands: a fencing
    // array. Scalar keys would collide with the entity patches.
    (void)next;
    Value::object_type body;
    body.emplace_back("fencing", Value::array(fencing_entries({scope}, state.fencing)));
    SNCF_TRY(write_recovery(RecordKind::FencingAdvanced, scope.to_key(), std::move(body),
                            ReasonCode::Accepted));
    ++state.counters.tokens_advanced_at_recovery;
  }

  if (recovery.resumed_from_snapshot) {
    recovery.detail = std::string(recovery.detail) + "; resumed from snapshot";
  }
  return {};
}

Result<void> Fabric::Impl::initialize() noexcept {
  if (options.read_only) {
    // Inspection mode: rebuild the in-memory view and change nothing durable.
    const bool have_snapshot = journal->report().snapshot_sequence > 0U;
    if (have_snapshot) {
      auto loaded = load_snapshot_state();
      if (!loaded.ok()) {
        recovery.disposition = RecoveryDisposition::SnapshotRejected;
        recovery.reason = loaded.code();
        recovery.detail = loaded.status().detail();
        if (journal->first_sequence().value() > 1U) {
          return loaded.status();
        }
        state = FabricState{};
        state.next_event = 1;
      }
    }
    auto replayed = replay();
    if (!replayed.ok()) {
      return replayed.status();
    }
    recovery.detail = "opened read-only; no recovery record was written";
    return {};
  }
  const bool have_snapshot = journal->report().snapshot_sequence > 0U;
  if (have_snapshot) {
    auto loaded = load_snapshot_state();
    if (!loaded.ok()) {
      recovery.disposition = RecoveryDisposition::SnapshotRejected;
      recovery.reason = loaded.code();
      recovery.detail = loaded.status().detail();
      if (journal->first_sequence().value() > 1U) {
        recovery.detail += "; journal no longer covers the full history, so recovery is refused";
        return loaded.status();
      }
      state = FabricState{};
      state.next_event = 1;
    }
  }
  auto replayed = replay();
  if (!replayed.ok()) {
    return replayed.status();
  }
  // A snapshot that reaches past the end of the journal belongs to a compaction
  // that did not finish: the next record has to follow the snapshot.
  if (recovery.resumed_from_snapshot &&
      journal->next_sequence().value() <= state.last_sequence.value()) {
    SNCF_TRY(journal->rewrite(RecordSequence::from_value(state.last_sequence.value() + 1U)));
  }
  auto recovered = conservative_recovery();
  if (!recovered.ok()) {
    return recovered.status();
  }
  state.counters.journal_records_dropped_on_recovery = recovery.records_dropped;
  return {};
}

Result<std::unique_ptr<Fabric>> Fabric::open(Options options) noexcept {
  if (options.store_directory.empty()) {
    return Status(ReasonCode::RefusedJournalUnavailable, "a store directory is required");
  }
  if (options.config.max_attempts_per_instance == 0U) {
    return Status(ReasonCode::RefusedInvalidRange, "an instance needs room for at least one attempt");
  }
  auto owner = std::make_unique<StoreOwner>();
  if (!options.read_only) {
    SNCF_TRY(owner->acquire(options.store_directory));
  }
  Journal::Options journal_options;
  journal_options.directory = options.store_directory;
  journal_options.max_record_bytes = options.config.max_record_bytes;
  journal_options.max_records_between_compactions = options.config.max_journal_records;
  journal_options.max_journal_bytes = options.config.max_journal_bytes;
  journal_options.sync_on_commit = options.sync_on_commit;
  journal_options.read_only = options.read_only;

  auto opened = Journal::open(std::move(journal_options));
  SNCF_TRY(opened);
  auto journal = std::move(opened.value());
  if (!recovery_is_usable(journal->report().disposition)) {
    return Status(journal->report().reason, journal->report().detail);
  }
  auto impl = std::make_unique<Impl>(std::move(options), std::move(journal));
  impl->owner = std::move(owner);
  auto initialized = impl->initialize();
  if (!initialized.ok()) {
    return initialized.status();
  }
  return std::unique_ptr<Fabric>(new Fabric(std::move(impl)));
}

Fabric::Fabric(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Fabric::~Fabric() { shutdown(); }

// --- operations forwarded to the implementation -----------------------------

#define SNCF_FORWARD_LOCKED(expr)                  \
  std::lock_guard<std::mutex> guard(impl_->mutex); \
  if (impl_->options.read_only) {                  \
    return Status(ReasonCode::RefusedReadOnlyStore, "the store was opened read-only"); \
  }                                          \
  return impl_->expr

Result<SmartNicRegistration> Fabric::register_smartnic(RegisterSmartNicRequest request) noexcept {
  SNCF_FORWARD_LOCKED(register_smartnic(std::move(request)));
}

Result<DeviceRegistration> Fabric::register_device(RegisterDeviceRequest request) noexcept {
  SNCF_FORWARD_LOCKED(register_device(std::move(request)));
}

Result<PackageRegistration> Fabric::register_package(RegisterPackageRequest request) noexcept {
  SNCF_FORWARD_LOCKED(register_package(std::move(request)));
}

Result<EvidenceAcceptance> Fabric::submit_capability_evidence(CapabilityEvidenceRequest request) noexcept {
  SNCF_FORWARD_LOCKED(submit_capability_evidence(std::move(request)));
}

Result<EvidenceAcceptance> Fabric::submit_observation(ObservationRequest request) noexcept {
  SNCF_FORWARD_LOCKED(submit_observation(std::move(request)));
}

Result<EvidenceAcceptance> Fabric::reverify_evidence(ReverifyEvidenceRequest request) noexcept {
  SNCF_FORWARD_LOCKED(reverify_evidence(std::move(request)));
}

Result<AuthorityGrant> Fabric::acquire_authority(AcquireAuthorityRequest request) noexcept {
  SNCF_FORWARD_LOCKED(acquire_authority(std::move(request)));
}

Result<CommandOutcome> Fabric::release_authority(ReleaseAuthorityRequest request) noexcept {
  SNCF_FORWARD_LOCKED(release_authority(std::move(request)));
}

Result<DeploymentPlan> Fabric::plan_deployment(const PlanRequest& request) const noexcept {
  SNCF_FORWARD_LOCKED(plan_deployment(request));
}

Result<ActivationGrant> Fabric::activate(ActivateRequest request) noexcept {
  SNCF_FORWARD_LOCKED(activate(std::move(request)));
}

Result<CommandOutcome> Fabric::acknowledge(AcknowledgeRequest request) noexcept {
  SNCF_FORWARD_LOCKED(acknowledge(std::move(request)));
}

Result<CommandOutcome> Fabric::report_effect(EffectReportRequest request) noexcept {
  SNCF_FORWARD_LOCKED(report_effect(std::move(request)));
}

Result<IntentAcceptance> Fabric::request_quiesce(QuiesceRequest request) noexcept {
  SNCF_FORWARD_LOCKED(request_quiesce(std::move(request)));
}

Result<IntentAcceptance> Fabric::request_withdraw(WithdrawRequest request) noexcept {
  SNCF_FORWARD_LOCKED(request_withdraw(std::move(request)));
}

Result<IntentAcceptance> Fabric::request_rollback(RollbackRequest request) noexcept {
  SNCF_FORWARD_LOCKED(request_rollback(std::move(request)));
}

#undef SNCF_FORWARD_LOCKED

// --- inspection -------------------------------------------------------------

Result<InstanceRecord> Fabric::inspect_instance(FunctionInstanceId instance) const noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  const InstanceRecord* found = impl_->state.find_instance(instance);
  if (found == nullptr) {
    return Status(ReasonCode::RefusedUnknownInstance, "no such function instance");
  }
  return *found;
}

Result<Explanation> Fabric::explain_instance(FunctionInstanceId instance) const noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  const InstanceRecord* found = impl_->state.find_instance(instance);
  if (found == nullptr) {
    return Status(ReasonCode::RefusedUnknownInstance, "no such function instance");
  }
  Explanation explanation;
  explanation.operation = "describe_instance";
  explanation.subject = subject_of(instance);
  explanation.accepted = true;
  explanation.primary_reason = found->last_reason;
  explanation.epoch = impl_->state.epoch;
  explanation.at = impl_->now();
  explanation.factors.push_back(factor_of(found->last_reason, explanation.subject,
                                          std::string("lifecycle=") + std::string(lifecycle_state_name(found->lifecycle)) +
                                              " desired=" + std::string(desired_state_name(found->desired))));
  explanation.factors.push_back(
      factor_of(ReasonCode::Accepted, explanation.subject,
                std::string("authority=") + std::string(authority_state_name(found->authority)) +
                    " lease=" + std::to_string(found->lease.value())));
  explanation.factors.push_back(
      factor_of(ReasonCode::Accepted, explanation.subject,
                std::string("freshness=") + std::string(freshness_name(found->freshness)) +
                    " policy_generation=" + std::to_string(found->policy_generation.value())));
  explanation.factors.push_back(
      factor_with_generation(ReasonCode::Accepted, explanation.subject, "deployment_generation",
                             found->deployment_generation.value()));
  explanation.factors.push_back(
      factor_with_generation(ReasonCode::Accepted, explanation.subject, "fencing_token", found->token.value()));
  if (found->pending_intent_ambiguous) {
    explanation.factors.push_back(
        factor_of(ReasonCode::RefusedAmbiguousPendingReverification, explanation.subject,
                  "the last activation crossed a crash boundary and stays ambiguous until reverified"));
  }
  if (!found->last_effect_digest.is_zero()) {
    // The claim is reported together with the digest of the enforcement-side
    // report that produced it, so the explanation is checkable end to end.
    explanation.factors.push_back(factor_with_evidence(
        ReasonCode::Accepted, explanation.subject,
        std::string("last_effect=") + std::string(effect_outcome_name(found->last_effect_outcome)),
        found->last_effect_digest));
  }
  return explanation;
}

Result<Explanation> Fabric::explain_last_decision() const noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  if (!impl_->has_last_decision) {
    return Status(ReasonCode::RefusedMissingEvidence, "no decision has been made yet");
  }
  return impl_->last_decision;
}

std::vector<FabricEvent> Fabric::events() const noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  return impl_->state.events;
}

std::vector<FabricEvent> Fabric::history() const noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  return impl_->state.history;
}

FabricCounters Fabric::counters() const noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  return impl_->state.counters;
}

ReasonCounters Fabric::reasons() const noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  return impl_->state.reasons;
}

RecoveryReport Fabric::recovery() const noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  return impl_->recovery;
}

CoordinatorEpoch Fabric::epoch() const noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  return impl_->state.epoch;
}

BootId Fabric::boot() const noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  return impl_->state.boot;
}

const FabricConfig& Fabric::config() const noexcept { return impl_->options.config; }

Value Fabric::Impl::export_value_locked() const {
  Value durable = state_to_value(state);
  Value::array_type events;
  events.reserve(state.events.size());
  for (const auto& event : state.events) {
    events.push_back(Value::object({
        {"at", Value::uint_value(event.at.value())},
        {"detail", Value::string(event.detail)},
        {"reason", Value::string(std::string(reason_name(event.reason)))},
        {"sequence", Value::uint_value(event.sequence.value())},
        {"subject", Value::string(event.subject)},
    }));
  }
  Value::object_type runtime_fields;
  runtime_fields.emplace_back("counters", state.counters.to_value());
  runtime_fields.emplace_back("events", Value::array(std::move(events)));
  runtime_fields.emplace_back("reasons", state.reasons.to_value());
  runtime_fields.emplace_back("recovery", recovery.to_value());
  runtime_fields.emplace_back("volatile", Value::boolean(true));
  return Value::object({
      {"durable", durable},
      {"durable_digest", Value::string(durable.digest().to_hex())},
      {"runtime", Value::object(std::move(runtime_fields))},
      {"schema", Value::uint_value(kExportSchemaVersion)},
      {"semantics", Value::string(std::string(semantics_id()))},
      {"version", Value::string(std::string(version_string()))},
  });
}

Value Fabric::export_value() const {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  return impl_->export_value_locked();
}

std::string Fabric::export_canonical() const {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  return impl_->export_value_locked().to_canonical();
}

Digest256 Fabric::durable_digest() const {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  return state_to_value(impl_->state).digest();
}

Result<RecordSequence> Fabric::Impl::compact_locked() noexcept {
  const Value document = state_to_value(state);
  // The snapshot takes the place of the history, so it is decoded once before.
  FabricState probe;
  auto written = state_from_value(document, probe, options.config);
  if (written.ok()) {
    written = journal->write_snapshot(document, state.last_sequence);
  }
  if (!written.ok()) {
    record_reason(written.code());
    emit_event(written.code(), "store", written.status().detail());
    return written.status();
  }
  ++state.counters.journal_compactions;
  emit_event(ReasonCode::Accepted, "store", "snapshot written and journal rewritten");
  return state.last_sequence;
}

Result<RecordSequence> Fabric::compact() noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  if (!impl_->running) {
    return Status(ReasonCode::RefusedShuttingDown, "the runtime is shutting down");
  }
  return impl_->compact_locked();
}

void Fabric::shutdown() noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  if (!impl_->running) {
    return;
  }
  impl_->running = false;
  impl_->journal->close();
  impl_->owner->release();
  impl_->emit_event(ReasonCode::Accepted, "runtime", "shutdown complete");
}

bool Fabric::is_running() const noexcept {
  std::lock_guard<std::mutex> guard(impl_->mutex);
  return impl_->running;
}

}  // namespace sncf
