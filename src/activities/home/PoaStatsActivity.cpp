#include "PoaStatsActivity.h"

#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <TrustedTime.h>
#include <Utf8.h>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "activities/network/WifiSelectionActivity.h"
#include "activities/reader/TwoSlotFile.h"
#include "components/TouchActionButtons.h"
#include "components/TouchHeaderBackButton.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/WifiUtils.h"

#if defined(CONFIG_IDF_TARGET_ESP32C3) && defined(__GNUC__) && __GNUC__ >= 12
// Keep the dashboard's cold UI and snapshot code within the C3 OTA app slot.
#pragma GCC optimize("Os", "no-inline-functions", "no-inline-small-functions")
#endif

namespace {
using namespace poa_stats;

constexpr char kTag[] = "POA";
constexpr char kV5Cache[ChainCount][2][36] = {
    {"/.crosspoint/poa_dashboard_v5_ar", "/.crosspoint/poa_dashboard_v5_ar.b"},
    {"/.crosspoint/poa_dashboard_v5_gn", "/.crosspoint/poa_dashboard_v5_gn.b"},
};
constexpr char kPreviousCache[ChainCount][2][36] = {
    {"/.crosspoint/poa_dashboard_v4_ar", "/.crosspoint/poa_dashboard_v4_ar.b"},
    {"/.crosspoint/poa_dashboard_v4_gn", "/.crosspoint/poa_dashboard_v4_gn.b"},
};
constexpr char kLegacyCache[] = "/.crosspoint/poa_stats_v1.bin";
constexpr char kLegacyBackup[] = "/.crosspoint/poa_stats_v1.bin.bak";
constexpr uint32_t kWorkerStack = 6144;
constexpr int kMargin = 22;
constexpr int kSmall = UI_10_FONT_ID;
constexpr int kBody = UI_12_FONT_ID;
#if CROSSINK_SCALABLE_FONTS
constexpr int kHeading = kBody;
#else
constexpr int kHeading = BITTER_16_FONT_ID;
#endif
constexpr int kHeaderBytes = DetailHeaderBytes;
constexpr int kOrgGap = 16;
constexpr auto kBold = EpdFontFamily::BOLD;

using LegacyRecord = std::array<uint8_t, 72>;
constexpr size_t kPreviousPayload = offsetof(ChainData, registryAt);
static_assert(sizeof(Snapshot) == 32 && offsetof(Snapshot, indexedAt) == 16);
static_assert(kPreviousPayload == 7472 && V6SummaryBytes == 7488 && V7SummaryBytes == 7552 && V8SummaryBytes == 7584 &&
              sizeof(OrgFinance) == 120 && sizeof(ChainData) == 8304);
static_assert(sizeof(Dashboard) < 17000);

bool legacyAccepted(const uint8_t* bytes, size_t size) {
  return size == sizeof(LegacyRecord) && progress_record::readU32(bytes) == 1 &&
         progress_record::readU32(bytes + 4) == progress_record::crc32(bytes + 8, size - 8);
}

[[gnu::noinline]] bool validStamp(const Snapshot& protocol, uint8_t flags, uint32_t at, uint32_t block) {
  return !flags || ((flags == Known || flags == (Known | Bounded)) && at >= 1577836800 && at <= protocol.indexedAt &&
                    block && block <= protocol.block);
}

bool validChain(const ChainData& data, Chain chain) {
  const auto& protocol = data.protocol;
  if (!isValid(data.protocol) || data.orgCount > OrgLimit || data.membership > Membership::NoIdentity ||
      ((data.adoption.recentFlags & Known) && (!isValid(data.adoption) || data.adoption.recentWallets > RecentLimit)) ||
      data.walletUnion > ChainCount * RecentLimit || data.taskCounts.completed > data.taskCounts.created ||
      !validStamp(protocol, data.taskCounts.flags, data.taskCounts.indexedAt, data.taskCounts.block) ||
      (chain == Arbitrum && (!data.orgCount || memcmp(data.orgs[0].id, PoaOrgId, sizeof(PoaOrgId)) != 0)))
    return false;
  for (const auto* cash : {&data.bounties, &data.claims, &data.openBounties})
    if (cash->remainder >= NanoScale || !validStamp(protocol, cash->flags, cash->indexedAt, cash->block)) return false;
  for (unsigned i = 0; i < data.orgCount; ++i) {
    const auto& org = data.orgs[i];
    const auto& finance = data.finance[i];
    if (org.id[66] != '\0' || org.name[48] != '\0' || org.manager[42] != '\0' || org.role[44] != '\0' ||
        isPersonalOrgExcluded(chain, org.id) || reviewCount(org) > 65 || org.voteItems > OpenLimit ||
        org.taskCount > TaskLimit + 1 || org.ballotItems > BallotLimit)
      return false;
    if (finance.member[23] || finance.supply[23] || finance.share > 1000000) return false;
    for (const auto& stamp : finance.stamps)
      if ((stamp.at == 0) != (stamp.block == 0) || !validStamp(protocol, stamp.at ? Known : 0, stamp.at, stamp.block))
        return false;
    for (unsigned j = 0; j < i; ++j) {
      if (!strcmp(org.id, data.orgs[j].id)) return false;
    }
    for (const auto& vote : org.votes) {
      if (vote.title[sizeof(vote.title) - 1] != '\0') return false;
    }
    for (const auto& task : org.tasks) {
      if (task.title[sizeof(task.title) - 1] != '\0') return false;
    }
    for (const auto& ballot : org.ballots) {
      if (ballot.title[sizeof(ballot.title) - 1] != '\0') return false;
    }
  }
  return true;
}

// A fixed header identifies each slot without reading both payloads into RAM.
// Reopen only after closing the header reader, as required by SdFat.
bool readSlot(Chain chain, int slot, uint8_t (&header)[kHeaderBytes], unsigned version, ChainData* data = nullptr) {
  const bool hasDetails = version >= 6;
  const auto* path = hasDetails ? detailCache(chain, slot) : (version == 4 ? kPreviousCache : kV5Cache)[chain][slot];
  if (!Storage.exists(path)) return false;
  HalFile file;
  if (!Storage.openFileForRead(kTag, path, file)) return false;
  const auto length = file.fileSize();
  const bool haveHeader = file.read(header, sizeof(header)) == sizeof(header);
  const auto marker = haveHeader ? progress_record::readU32(header) : 0;
  if (hasDetails) version = (marker - cacheMarker(chain, 0)) >> 1;
  const size_t size = version == 4 ? kPreviousPayload : summaryBytes(version);
  const bool headerOk = (hasDetails ? length >= kHeaderBytes + size : length == kHeaderBytes + size) &&
                        (!hasDetails || (version >= 6 && version <= DashboardVersion)) &&
                        marker == cacheMarker(chain, version) &&
                        progress_record::readU32(header + 12) == progress_record::crc32(header, 12);
  bool valid = headerOk;
  if (headerOk && data) {
    auto* bytes = reinterpret_cast<uint8_t*>(data);
    memset(bytes + size, 0, sizeof(ChainData) - size);
    valid =
        file.read(bytes, size) == size && progress_record::readU32(header + 8) == progress_record::crc32(bytes, size);
    if (valid && version == 4) {
      data->registryAt = data->adoption.indexedAt;
      data->walletBlocks = {};
      data->walletUnion = 0;
      data->reserved = {};
    }
    if (valid && hasDetails)
      valid = length ==
              (unsigned(data->reserved[0]) | unsigned(data->reserved[1]) << 8 | unsigned(data->reserved[2]) << 16);
    valid = valid && validChain(*data, chain);
    if (valid && version < 6) {
      for (auto& org : data->orgs) {
        if (org.reviewCount == ReviewLimit) org.reviewCount |= ReviewBounded;
      }
    }
  }
  const bool closed = file.close();
  if (!valid || !closed) LOG_ERR(kTag, "Invalid dashboard cache slot %s", path);
  return valid && closed;
}

bool loadChain(Chain chain, ChainData& data, int8_t& slot, uint32_t& seq) {
  for (const unsigned version : {DashboardVersion, 5U, 4U}) {
    uint8_t first[kHeaderBytes], second[kHeaderBytes];
    const bool primary = readSlot(chain, 0, first, version);
    const bool backup = readSlot(chain, 1, second, version);
    const int candidate = backup && (!primary || progress_record::seqNewer(progress_record::readU32(second + 4),
                                                                           progress_record::readU32(first + 4)));
    for (const int attempt : {candidate, 1 - candidate}) {
      if (!(attempt == 0 ? primary : backup) || !readSlot(chain, attempt, first, version, &data)) continue;
      seq = version >= 6 ? progress_record::readU32(first + 4) : 0;
      slot = version >= 6 ? attempt : -1;
      return true;
    }
  }
  data.~ChainData();
  new (&data) ChainData{};
  slot = -1;
  return false;
}

bool saveChain(Chain chain, ChainData& data, int8_t& slot, uint32_t& seq) {
  const int next = slot == 0 ? 1 : 0;
  const auto path = detailCache(chain, next);
  auto file = Storage.open(path, O_RDWR);
  if (!file) {
    LOG_ERR(kTag, "Cannot open dashboard SD slot for chain %u", unsigned(chain));
    return false;
  }
  const size_t length = file.fileSize();
  for (unsigned i = 0; i < data.reserved.size(); ++i) data.reserved[i] = length >> (i * 8);
  uint8_t header[kHeaderBytes];
  const auto* bytes = reinterpret_cast<const uint8_t*>(&data);
  progress_record::writeU32(header, cacheMarker(chain, DashboardVersion));
  progress_record::writeU32(header + 4, seq + 1);
  progress_record::writeU32(header + 8, progress_record::crc32(bytes, sizeof(data)));
  progress_record::writeU32(header + 12, progress_record::crc32(header, 12));
  const bool written = length >= kHeaderBytes + sizeof(data) && file.seek(kHeaderBytes) &&
                       file.write(bytes, sizeof(data)) == sizeof(data) && file.sync() && file.seek(0) &&
                       file.write(header, sizeof(header)) == sizeof(header);
  const bool synced = written && file.sync();
  const bool closed = file.close();
  if (!written || !synced || !closed) {
    Storage.remove(path);  // Discard the inactive file if the header commit could not be confirmed.
    LOG_ERR(kTag, "Dashboard SD slot write failed for chain %u", unsigned(chain));
    return false;
  }
  slot = next;
  ++seq;
  return true;
}

[[gnu::noinline]] void drawLine(const GfxRenderer& renderer, const Rect& area, int font, int y, const char* text,
                                EpdFontFamily::Style style = EpdFontFamily::REGULAR) {
  if (renderer.getTextWidth(font, text, style) <= area.width) {
    renderer.drawText(font, area.x, y, text, true, style);
  } else {
    const auto clipped = renderer.truncatedText(font, text, area.width, style);
    renderer.drawText(font, area.x, y, clipped.c_str(), true, style);
  }
}

[[gnu::noinline]] void drawPair(const GfxRenderer& renderer, const Rect& area, int font, int y, const char* left,
                                const char* right, EpdFontFamily::Style leftStyle = EpdFontFamily::REGULAR,
                                EpdFontFamily::Style rightStyle = EpdFontFamily::BOLD) {
  const int rightWidth = renderer.getTextWidth(font, right, rightStyle);
  if (rightWidth > area.width) {
    drawLine(renderer, area, font, y, right, rightStyle);
    return;
  }
  renderer.drawText(font, area.x + area.width - rightWidth, y, right, true, rightStyle);
  const Rect label{area.x, area.y, area.width - (rightWidth + 12), area.height};
  if (label.width > 0) drawLine(renderer, label, font, y, left, leftStyle);
}

[[gnu::noinline]] void formatCount(char* out, size_t size, uint64_t value, bool available, bool lowerBound) {
  if (available)
    snprintf(out, size, lowerBound ? "%" PRIu64 "+" : "%" PRIu64, value);
  else
    snprintf(out, size, "%s", tr(STR_POA_MISSING));
}

void drawMetric(const GfxRenderer& renderer, const Rect& area, int font, int y, StrId label, bool available,
                uint64_t value, bool lowerBound = false) {
  char count[24];
  formatCount(count, sizeof(count), value, available, lowerBound);
  drawPair(renderer, area, font, y, I18N.get(label), count);
}

constexpr int64_t kDay = 86400;

const char* coverage(uint32_t at, uint32_t indexed, uint32_t latest) {
  if (!at) return tr(STR_POA_NO_SNAPSHOT);
  return at < indexed || int64_t(latest) - at > kDay ? tr(STR_POA_STALE) : "";
}

void formatDate(char* out, size_t size, uint32_t epoch, int64_t now, uint32_t indexed = 0) {
  const time_t seconds = epoch, clock = now;
  struct tm utc{}, clockUtc{};
  gmtime_r(&seconds, &utc);
  const bool sameYear = now && gmtime_r(&clock, &clockUtc) && utc.tm_year == clockUtc.tm_year;
  // Preserve the exact UTC time near an indexed or wall-clock deadline. Labels always use absolute dates.
  const auto near = [epoch](int64_t reference) {
    const auto delta = int64_t(epoch) - reference;
    return delta >= -kDay && delta <= kDay;
  };
  const bool exact = indexed && (near(indexed) || near(now));
  static constexpr StrId months[] = {
      StrId::STR_MONTH_JAN_SHORT, StrId::STR_MONTH_FEB_SHORT, StrId::STR_MONTH_MAR_SHORT, StrId::STR_MONTH_APR_SHORT,
      StrId::STR_MONTH_MAY_SHORT, StrId::STR_MONTH_JUN_SHORT, StrId::STR_MONTH_JUL_SHORT, StrId::STR_MONTH_AUG_SHORT,
      StrId::STR_MONTH_SEP_SHORT, StrId::STR_MONTH_OCT_SHORT, StrId::STR_MONTH_NOV_SHORT, StrId::STR_MONTH_DEC_SHORT};
  int used = snprintf(out, size, "%s %d", I18N.get(months[utc.tm_mon]), utc.tm_mday);
  if (!sameYear && size_t(used) < size) used += snprintf(out + used, size - used, ", %d", utc.tm_year + 1900);
  if (exact && size_t(used) < size) snprintf(out + used, size - used, " %02d:%02d UTC", utc.tm_hour, utc.tm_min);
}

const char* chainName(poa_stats::Chain chain) {
  return chain == poa_stats::Arbitrum ? tr(STR_POA_ARBITRUM) : tr(STR_POA_GNOSIS);
}

const char* voteStatus(poa_stats::VoteStage stage) {
  using poa_stats::VoteStage;
  constexpr StrId labels[] = {
      StrId::STR_POA_MISSING,      StrId::STR_POA_MISSING,     StrId::STR_POA_VOTE_SCHEDULED,
      StrId::STR_POA_VOTE_EXPIRED, StrId::STR_POA_VOTE_CLOSED, StrId::STR_POA_VOTE_PASSED,
      StrId::STR_POA_VOTE_FAILED,  StrId::STR_POA_VOTE_EXECUTED,
  };
  const auto index = unsigned(stage);
  return I18N.get(labels[index <= unsigned(VoteStage::Executed) ? index : 0]);
}

bool voteWindowPassed(const Vote& vote, int64_t now) {
  return (vote.stage == VoteStage::Open && now >= vote.endAt) ||
         (vote.stage == VoteStage::Scheduled && now >= vote.startAt);
}

void formatAmount(char* out, size_t size, uint64_t nano, uint8_t flags) {
  using namespace poa_stats;
  if (!(flags & Known)) {
    snprintf(out, size, "%s", tr(STR_POA_MISSING));
    return;
  }
  if (flags & Dust) {
    snprintf(out, size, "%s0.000000001", flags & Bounded ? ">" : "<");
    // A positive lower bound below display precision only tells us it's above zero.
    if (flags & Bounded) snprintf(out, size, ">0");
    return;
  }
  const uint64_t whole = nano / NanoScale;
  const unsigned fraction = nano % NanoScale;
  if (fraction && whole < 100000) {
    const bool compact = whole && fraction >= 10000;
    snprintf(out, size, compact ? "%" PRIu64 ".%05u" : "%" PRIu64 ".%09u", whole,
             compact ? fraction / 10000 : fraction);
    char* end = out + strlen(out);
    while (end[-1] == '0') *--end = '\0';
  } else {
    snprintf(out, size, "%" PRIu64, whole);
  }
  if (flags & Bounded) {
    const size_t used = strlen(out);
    if (used + 1 < size) {
      out[used] = '+';
      out[used + 1] = '\0';
    }
  }
}

}  // namespace

PoaStatsActivity::PoaStatsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : Activity("PoaStats", renderer, mappedInput) {}

void PoaStatsActivity::onEnter() {
  Activity::onEnter();
  for (auto chain : {Arbitrum, Gnosis}) {
    persisted[chain] = loadChain(chain, cached[chain], slot[chain], sequence[chain]);
  }
  if (!persisted[Arbitrum] || !persisted[Gnosis]) {
    LegacyRecord bytes{};
    if (two_slot::read(kTag, kLegacyCache, kLegacyBackup, sizeof(bytes), legacyAccepted, bytes.data())) {
      for (auto chain : {Arbitrum, Gnosis}) {
        if (persisted[chain]) continue;
        Snapshot old;
        memcpy(&old, bytes.data() + 8 + chain * sizeof(old), sizeof(old));
        if (!isValid(old) || old.reserved) continue;
        old.recentWallets = 0;
        old.recentFlags = 0;
        old.legacySubmitted = 0;
        old.registryFlags = 3;
        cached[chain].protocol = old;
        cached[chain].adoption = old;
        cached[chain].registryAt = old.indexedAt;
        persisted[chain] = true;
      }
    }
  }
  setPoaPin(cached[Arbitrum]);
  if constexpr (DetailedTrace)
    LOG_DBG(kTag, "Loaded dashboard blocks Arbitrum=%lu Gnosis=%lu",
            static_cast<unsigned long>(cached[Arbitrum].protocol.block),
            static_cast<unsigned long>(cached[Gnosis].protocol.block));
  requestUpdate();
}

void PoaStatsActivity::onExit() {
  if (worker) {
    cancelled.store(true);
    while (!done.load()) delay(10);
    releaseWorker();
  }
  releaseWifi();
  Activity::onExit();
}

void PoaStatsActivity::startRefresh() {
  if (hasActiveStationWifiConnection()) {
    startWorker();
    return;
  }

  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) {
    LOG_ERR(kTag, "Cannot allocate Wi-Fi selection");
    {
      RenderLock lock(*this);
      status.fill(Status::Failed);
    }
    requestUpdate();
    return;
  }

  ownsWifi = true;
  {
    RenderLock lock(*this);
    phase = Phase::Wifi;
  }
  startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
    {
      RenderLock lock(*this);
      transitionRefresh = {};
    }
    if (!result.isCancelled && hasActiveStationWifiConnection()) {
      startWorker();
    } else {
      releaseWifi();
      RenderLock lock(*this);
      phase = Phase::Idle;
      if (!result.isCancelled) status.fill(Status::Failed);
    }
  });
}

void PoaStatsActivity::startWorker() {
  cancelled.store(false);
  done.store(false);
  if (xTaskCreate(workerEntry, "PoaStats", kWorkerStack, this, 1, &worker) != pdPASS) {
    LOG_ERR(kTag, "Cannot allocate %lu-byte network task stack", static_cast<unsigned long>(kWorkerStack));
    worker = nullptr;
    incoming.reset();
    releaseWifi();
    {
      RenderLock lock(*this);
      phase = Phase::Idle;
      status.fill(Status::Failed);
    }
  } else {
    RenderLock lock(*this);
    phase = Phase::Fetching;
  }
  requestUpdate();
}

void PoaStatsActivity::workerEntry(void* context) {
  auto& activity = *static_cast<PoaStatsActivity*>(context);
  activity.updatedChains =
      poa_stats::refresh(activity.incoming, activity.cached, activity.slot, activity.staged, activity.cancelled);
  activity.done.store(true);  // Last access to the activity.
#ifndef SIMULATOR
  vTaskDelete(nullptr);
#endif
}

void PoaStatsActivity::releaseWorker() {
#ifdef SIMULATOR
  vTaskDelete(worker);
#endif
  worker = nullptr;
}

void PoaStatsActivity::releaseWifi() {
  if (!ownsWifi) return;
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    WiFi.mode(WIFI_OFF);
  }
  ownsWifi = false;
}

namespace {
struct Total {
  uint64_t value = 0;
  bool available = false;
  bool partial = false;

  void add(bool known, uint64_t amount, bool bounded = false) {
    partial |= !known || bounded;
    if (!known) return;
    available = true;
    if (amount > UINT64_MAX - value) {
      value = UINT64_MAX;
      partial = true;
    } else {
      value += amount;
    }
  }
};

struct PersonalTotals {
  Total members, tasks, votes, completed;
};

void takeOldest(uint32_t& oldest, uint32_t at) {
  if (at && (!oldest || at < oldest)) oldest = at;
}

struct CashTotal {
  Total cents;
  uint64_t fraction = 0;

  void add(const CashPaid& source) {
    const bool known = source.flags & Known;
    constexpr uint32_t nanoPerCent = NanoScale / 100;
    constexpr uint64_t attoPerCent = nanoPerCent * NanoScale;
    if (known) fraction += (source.nano % nanoPerCent) * NanoScale + source.remainder;
    cents.add(known, source.nano / nanoPerCent + fraction / attoPerCent, source.flags & Bounded);
    fraction %= attoPerCent;
  }
};

struct WorkTotals {
  Total created, completed;
  CashTotal bounties, claims, cash, open;
  uint32_t indexedAt = 0;

  bool paidStale = false;

  bool partial() const { return paidStale || created.partial || cash.cents.partial || open.cents.partial; }
};

WorkTotals workTotals(const Dashboard& dashboard) {
  WorkTotals result;
  const auto& arb = dashboard[Arbitrum];
  const auto& gnosis = dashboard[Gnosis];
  const bool paired = arb.openPeerBlock == gnosis.protocol.block && gnosis.openPeerBlock == arb.protocol.block;
  for (const auto& chain : dashboard) {
    const auto& open = chain.openBounties;
    result.open.add(paired && open.block == chain.protocol.block ? open : CashPaid{});
    takeOldest(result.indexedAt, open.indexedAt);
    const auto& tasks = chain.taskCounts;
    result.created.add(tasks.flags & Known, tasks.created, tasks.flags & Bounded);
    result.completed.add(tasks.flags & Known, tasks.completed, tasks.flags & Bounded);
    takeOldest(result.indexedAt, tasks.indexedAt);
    for (bool claims : {false, true}) {
      const auto& source = claims ? chain.claims : chain.bounties;
      result.paidStale |= (source.flags & Known) && source.block != chain.protocol.block;
      (claims ? result.claims : result.bounties).add(source);
      result.cash.add(source);
      takeOldest(result.indexedAt, source.indexedAt);
    }
  }
  return result;
}

struct ProtocolTotals {
  Total orgs, wallets;
  uint32_t registryAt = 0;
  uint32_t activityAt = 0;
};

ProtocolTotals protocolTotals(const Dashboard& dashboard) {
  ProtocolTotals out;
  const auto& arb = dashboard[Arbitrum];
  const auto& gnosis = dashboard[Gnosis];
  const bool paired = (arb.adoption.recentFlags & gnosis.adoption.recentFlags & Known) &&
                      arb.walletBlocks[Arbitrum] == arb.adoption.block &&
                      arb.walletBlocks[Gnosis] == gnosis.adoption.block;
  for (const auto& chain : dashboard) {
    const auto& source = chain.adoption;
    const bool registryKnown = (source.registryFlags & 1) && chain.registryAt;
    out.orgs.add(registryKnown, source.organizations);
    if (registryKnown) takeOldest(out.registryAt, chain.registryAt);
    if (!(source.recentFlags & Known)) continue;
    out.wallets.available = true;
    out.wallets.value = std::max<uint64_t>(out.wallets.value, source.recentWallets);
    takeOldest(out.activityAt, source.indexedAt);
  }
  if (paired) out.wallets.value = arb.walletUnion;
  // A complete empty set also makes the union provable from chain-local counts.
  const auto empty = [](const Snapshot& source) { return source.recentFlags == Known && source.recentWallets == 0; };
  const bool bothKnown = arb.adoption.recentFlags & gnosis.adoption.recentFlags & Known;
  out.wallets.partial = !(paired || (bothKnown && (empty(arb.adoption) || empty(gnosis.adoption)))) ||
                        ((arb.adoption.recentFlags | gnosis.adoption.recentFlags) & Bounded);
  return out;
}

uint32_t overviewUpdatedAt(const Dashboard& dashboard, uint32_t oldest) {
  for (const auto& chain : dashboard) {
    if (chain.membership != Membership::Complete && chain.membership != Membership::Bounded) continue;
    takeOldest(oldest, chain.membershipAt);
    for (unsigned i = 0; i < chain.orgCount; ++i) {
      const auto& org = chain.orgs[i];
      if (!org.roles) continue;
      takeOldest(oldest, org.tasksAt);
      takeOldest(oldest, org.historyAt);
    }
  }
  return oldest;
}

PersonalTotals totals(const Dashboard& dashboard) {
  PersonalTotals out;
  for (const auto& chain : dashboard) {
    const bool known = chain.membership == Membership::Complete || chain.membership == Membership::Bounded;
    const bool bounded = chain.membership == Membership::Bounded;
    out.members.add(known, 0, bounded);
    if (!known) continue;
    unsigned members = 0;
    for (unsigned i = 0; i < chain.orgCount; ++i) {
      const auto& org = chain.orgs[i];
      if (!org.roles) continue;
      ++members;
      out.tasks.add(org.tasksAt != 0, org.taskCount, org.taskCount > TaskLimit);
      out.votes.add(org.historyAt != 0, org.votesCast);
      out.completed.add(org.historyAt != 0, org.completed);
    }
    out.members.add(true, members);
    if (!members && !bounded) {
      for (auto* metric : {&out.tasks, &out.votes, &out.completed}) metric->add(true, 0);
    }
  }
  if (out.members.partial) {
    for (auto* metric : {&out.tasks, &out.votes, &out.completed}) metric->partial = true;
  }
  return out;
}

bool isPartialRefresh(const ChainData& chain) {
  const auto at = chain.protocol.indexedAt;
  if (!(chain.protocol.registryFlags & 1) || !(chain.protocol.recentFlags & Known) || chain.fund.indexedAt != at ||
      chain.operations.indexedAt != at || chain.membershipBlock != chain.protocol.block ||
      chain.taskCounts.block != chain.protocol.block || chain.bounties.block != chain.protocol.block ||
      chain.claims.block != chain.protocol.block || chain.openBounties.block != chain.protocol.block ||
      !chain.openPeerBlock || chain.membership == Membership::NoIdentity)
    return true;
  for (unsigned i = 0; i < chain.orgCount; ++i) {
    const auto& org = chain.orgs[i];
    if (org.governanceAt != at || org.reviewAt != at ||
        (org.roles && (org.tasksAt != at || org.historyAt != at || org.ballotsAt != at)))
      return true;
    for (const auto& stamp : chain.finance[i].stamps)
      if (stamp.block != chain.protocol.block) return true;
  }
  return false;
}

void number(char* out, size_t size, Total total) {
  formatCount(out, size, total.value, total.available, total.partial);
}

void formatCash(char* out, size_t size, const CashTotal& amount) {
  const auto& cents = amount.cents;
  if (!cents.available || (!cents.value && cents.partial)) {
    snprintf(out, size, "%s", tr(STR_POA_MISSING));
  } else if (!cents.value && amount.fraction) {
    snprintf(out, size, "<$0.01");
  } else {
    snprintf(out, size, "$%" PRIu64 ".%02u%s", cents.value / 100, unsigned(cents.value % 100),
             cents.partial ? "+" : "");
  }
}

void formatFinanceCash(char* out, size_t size, uint64_t nano, bool known) {
  constexpr uint32_t nanoPerCent = NanoScale / 100;
  formatCash(out, size, {{nano / nanoPerCent, known, false}, nano % nanoPerCent});
}

Rect inset(Rect rect, int amount) {
  rect.x += amount;
  rect.width -= 2 * amount;
  return rect;
}

void chevron(const GfxRenderer& renderer, int x, int y) {
  renderer.drawLine(x - 5, y - 5, x, y);
  renderer.drawLine(x, y, x - 5, y + 5);
}

void drawRowFrame(const GfxRenderer& renderer, const Rect& rect, bool focused, bool border, bool arrow = true) {
  if (focused || border) {
    renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, focused ? 2 : 1, 6, true);
  } else {
    renderer.drawLine(rect.x + 10, rect.y + rect.height - 1, rect.x + rect.width - 11, rect.y + rect.height - 1);
  }
  if (focused) renderer.fillRect(rect.x + 5, rect.y + 8, 3, rect.height - 16);
  if (arrow) chevron(renderer, rect.x + rect.width - 13, rect.y + rect.height / 2);
}

void drawRow(const GfxRenderer& renderer, const Rect& rect, const char* label, const char* right, bool focused,
             int font = kBody, bool border = false) {
  drawRowFrame(renderer, rect, focused, border);
  const Rect inner{rect.x + 14, rect.y, rect.width - 42, rect.height};
  drawPair(renderer, inner, font, rect.y + (rect.height - renderer.getLineHeight(font)) / 2, label, right,
           EpdFontFamily::REGULAR, font == kBody || border ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
}

void drawOrgRow(const GfxRenderer& renderer, const Rect& rect, const char* name, const char* chain, bool focused) {
  drawRowFrame(renderer, rect, focused, false);
  const int chainWidth = std::min(renderer.getTextWidth(kSmall, chain), rect.width / 2);
  const int right = rect.x + rect.width - 28 - chainWidth;
  const int left = rect.x + 14;
  drawLine(renderer, Rect{left, rect.y, right - left - 12, rect.height}, kBody,
           rect.y + (rect.height - renderer.getLineHeight(kBody)) / 2, name, EpdFontFamily::BOLD);
  drawLine(renderer, Rect{right, rect.y, chainWidth, rect.height}, kSmall,
           rect.y + (rect.height - renderer.getLineHeight(kSmall)) / 2, chain);
}

[[gnu::noinline]] void drawWrapped(const GfxRenderer& renderer, const Rect& area, int font, int& y, const char* label,
                                 int lines, EpdFontFamily::Style style = EpdFontFamily::REGULAR) {
  for (const auto& line : renderer.wrappedText(font, label, area.width, lines, style)) {
    renderer.drawText(font, area.x, y, line.c_str(), true, style);
    y += renderer.getLineHeight(font);
  }
}

void drawEntry(const GfxRenderer& renderer, const Rect& rect, bool focused, const char* title, const char* subtitle,
               const char* status, int proposalLines = 0) {
  drawRowFrame(renderer, rect, focused, false);
  const Rect inner{rect.x + 14, rect.y, rect.width - 43, rect.height};
  int y = rect.y + 5;
  if (proposalLines == 2 && renderer.getTextWidth(kBody, title, kBold) > inner.width) {
    drawWrapped(renderer, inner, kBody, y, title, 2, kBold);
  } else {
    drawLine(renderer, inner, kBody, y, title, kBold);
    y += renderer.getLineHeight(kBody);
  }
  drawPair(renderer, inner, kSmall, y + 2, subtitle, status, EpdFontFamily::REGULAR, EpdFontFamily::REGULAR);
}

void drawDate(const GfxRenderer& renderer, const Rect& area, int y, StrId format, uint32_t at, int64_t now,
              uint32_t indexed) {
  char date[28], text[80];
  formatDate(date, sizeof(date), at, now, indexed);
  snprintf(text, sizeof(text), I18n::getInstance().get(format), date);
  drawLine(renderer, area, kSmall, y, text);
}

const char* modeName(VoteMode mode) { return mode == VoteMode::Hybrid ? tr(STR_POA_HYBRID) : tr(STR_POA_DIRECT); }

const char* personalCoverage(const ChainData& chain, uint32_t indexed, uint32_t latest,
                             uint32_t Org::* listStamp = nullptr) {
  const auto state = chain.membership;
  if (state == Membership::NoIdentity) return tr(STR_POA_NO_IDENTITY);
  if (state == Membership::Bounded) return tr(STR_POA_BOUNDED);
  uint32_t oldest = chain.membershipAt;
  bool incomplete = false;
  for (unsigned i = 0; i < chain.orgCount; ++i) {
    const auto& org = chain.orgs[i];
    if (!org.roles) continue;
    if (listStamp) {
      takeOldest(oldest, org.*listStamp);
      incomplete |= !(org.*listStamp);
    } else {
      takeOldest(oldest, org.tasksAt);
      takeOldest(oldest, org.historyAt);
      incomplete |= !org.tasksAt || !org.historyAt;
    }
  }
  const auto summary = coverage(oldest, indexed, latest);
  return !*summary && incomplete ? tr(STR_POA_PARTIAL_DATA) : summary;
}

void metricColumn(const GfxRenderer& renderer, const Rect& cell, const char* value, StrId label) {
  const auto font = renderer.getTextWidth(kHeading, value, EpdFontFamily::BOLD) <= cell.width ? kHeading : kSmall;
  drawLine(renderer, cell, font, cell.y, value, EpdFontFamily::BOLD);
  drawLine(renderer, cell, kSmall, cell.y + renderer.getLineHeight(kHeading) + 1, I18n::getInstance().get(label));
}

void drawProfileTotals(const GfxRenderer& renderer, const Rect& rect, const StrId (&labels)[3],
                       const Total (&values)[3], int secondRow) {
  const int cols = secondRow ? 2 : 3;
  const int width = rect.width / cols;
  for (int i = 0; i < 3; ++i) {
    char text[24];
    number(text, sizeof(text), values[i]);
    const Rect cell{rect.x + (i % cols) * width, rect.y + (i / cols) * secondRow, width - 5, rect.height};
    metricColumn(renderer, cell, text, labels[i]);
  }
}

void drawWorkTotals(const GfxRenderer& renderer, const Rect& area, const WorkTotals& work, int secondRow) {
  constexpr StrId labels[] = {StrId::STR_POA_TASKS_CREATED, StrId::STR_POA_TASKS_COMPLETED, StrId::STR_POA_CASH_PAID,
                              StrId::STR_POA_OPEN_BOUNTIES};
  const int cols = secondRow ? 2 : 4;
  const int width = area.width / cols;
  for (int i = 0; i < 4; ++i) {
    char text[24];
    if (i < 2) {
      auto count = i ? work.completed : work.created;
      if (count.partial && !count.value) count.available = false;
      number(text, sizeof(text), count);
    } else {
      formatCash(text, sizeof(text), i == 2 ? work.cash : work.open);
    }
    metricColumn(renderer, Rect{area.x + (i % cols) * width, area.y + (i / cols) * secondRow, width - 5, 0}, text,
                 labels[i]);
  }
}

const char* orgName(const Org& org) { return org.name[0] ? org.name : tr(STR_POA_UNNAMED_ORG); }
const char* taskName(const Task& task) { return task.title[0] ? task.title : tr(STR_POA_UNTITLED_TASK); }
const char* voteName(const Vote& vote) { return vote.title[0] ? vote.title : tr(STR_POA_VOTE_UNTITLED); }
const char* ballotName(const PersonalBallot& vote) { return vote.title[0] ? vote.title : tr(STR_POA_VOTE_UNTITLED); }
const char* taskStatus(const Task& task) {
  return task.state == TaskState::Submitted ? tr(STR_POA_SUBMITTED) : tr(STR_POA_ASSIGNED);
}

void drawProtocolChain(const GfxRenderer& renderer, const Rect& area, unsigned sheet, Chain chain,
                       const ChainData& data, uint32_t indexed, uint32_t latest) {
  const int small = renderer.getLineHeight(kSmall);
  int y = area.y;
  const auto unit = chain == Arbitrum ? tr(STR_POA_ETH) : tr(STR_POA_XDAI);
  const auto at = sheet == 1 ? data.fund.indexedAt : data.operations.indexedAt;
  drawPair(renderer, area, kSmall, y, chainName(chain), coverage(at, indexed, latest), EpdFontFamily::BOLD,
           EpdFontFamily::REGULAR);
  y += small + 10;
  char first[36], second[36], amount[24];
  if (sheet == 1) {
    formatAmount(amount, sizeof(amount), data.fund.inNano, data.fund.inFlags);
    snprintf(first, sizeof(first), "%s %s", amount, data.fund.inFlags & Known ? unit : "");
    formatAmount(amount, sizeof(amount), data.fund.outNano, data.fund.outFlags);
    snprintf(second, sizeof(second), "%s %s", amount, data.fund.outFlags & Known ? unit : "");
    drawPair(renderer, area, kSmall, y, tr(STR_POA_FUND_IN), first);
    drawPair(renderer, area, kSmall, y + small + 7, tr(STR_POA_FUND_OUT), second);
    const auto state = data.fund.state;
    if (state != FundState::Unknown) {
      drawLine(renderer, area, kSmall, y + 2 * (small + 7),
               state == FundState::Paused ? tr(STR_POA_FUND_PAUSED) : tr(STR_POA_FUND_ENABLED));
    }
  } else {
    const auto& ops = data.operations;
    drawMetric(renderer, area, kSmall, y, StrId::STR_POA_SPONSORED, ops.flags & Known, ops.sponsored,
               ops.flags & Bounded);
    formatAmount(amount, sizeof(amount), ops.gasNano, ops.gasFlags);
    snprintf(first, sizeof(first), "%s %s", amount, ops.gasFlags & Known ? unit : "");
    drawPair(renderer, area, kSmall, y + small + 7, tr(STR_POA_SPONSORED_GAS), first);
  }
}

[[gnu::noinline]] const char* financeCoverage(OrgFinance::Stamp stamp, uint32_t block, uint32_t baseline, uint32_t now) {
  if (!stamp.at) return "";
  return stamp.block != block ? tr(STR_POA_STALE) : coverage(stamp.at, baseline, now);
}

[[gnu::noinline]] void drawFinance(const GfxRenderer& renderer, Rect area, const OrgFinance& finance, uint32_t block,
                                   uint32_t baseline, uint32_t now, bool wide) {
  constexpr StrId headings[] = {StrId::STR_POA_ORG_CASH, StrId::STR_POA_MERKLE_REVENUE};
  constexpr StrId labels[] = {StrId::STR_POA_HELD, StrId::STR_POA_EXECUTOR, StrId::STR_POA_BOUNTY_POOL,
                              StrId::STR_POA_CASH_PAID, StrId::STR_POA_CLAIMABLE};
  constexpr OrgFinance::Pot pots[] = {OrgFinance::Held, OrgFinance::Executor, OrgFinance::BountyPool,
                                      OrgFinance::Claimed, OrgFinance::Claimable};
  const int step = renderer.getLineHeight(kSmall) + 5;
  const int top = area.y;
  if (wide) area.width = (area.width - 24) / 2;
  unsigned row = 0;
  for (unsigned group = 0; group <= OrgFinance::Revenue; ++group) {
    if (wide && group == OrgFinance::Revenue) {
      area.x += area.width + 24;
      area.y = top;
    }
    const auto stamp = finance.stamps[group];
    const auto state = financeCoverage(stamp, block, baseline, now);
    drawPair(renderer, area, kSmall, area.y, I18N.get(headings[group]), state, EpdFontFamily::BOLD,
             EpdFontFamily::REGULAR);
    area.y += step + 5;
    const unsigned end = group == OrgFinance::Pots ? 3 : 5;
    for (; row < end; ++row) {
      char text[24];
      formatFinanceCash(text, sizeof(text), finance.nano[pots[row]], stamp.at);
      const auto value = row == 2 && stamp.at && finance.aliased ? tr(STR_POA_SAME_POT) : text;
      drawPair(renderer, area, kSmall, area.y, I18N.get(labels[row]), value);
      area.y += step;
    }
    area.y += 18;
  }
}

void orgCount(const GfxRenderer& renderer, Rect cell, StrId label, unsigned value, bool known, bool bounded,
              bool action = false) {
  char text[24];
  formatCount(text, sizeof(text), value, known, bounded);
  renderer.drawText(kBody, cell.x, cell.y, text, true, kBold);
  const int indent = renderer.getTextWidth(kBody, text, kBold) + 8;
  cell.x += indent;
  cell.width -= indent + (action ? 17 : 0);
  const auto* name = I18N.get(label);
  drawLine(renderer, cell, kSmall, cell.y + 2, name);
  if (action)
    chevron(renderer, cell.x + std::min(cell.width, renderer.getTextWidth(kSmall, name)) + 11,
             cell.y + renderer.getLineHeight(kBody) / 2);
}

void orgRole(char* text, size_t size, const Org& org) {
  const auto role = org.role[0] ? org.role : org.roles ? tr(STR_POA_ROLE_ACTIVE) : "";
  if (org.roles > 1)
    snprintf(text, size, "%s +%u", role, unsigned(org.roles - 1));
  else
    snprintf(text, size, "%s", role);
}

void orgChainSuffix(char* text, size_t size, Chain chain) {
  snprintf(text, size, " · %s", chainName(chain));
}

const char* sharePercent(char* text, size_t size, const OrgFinance& finance) {
  if (!finance.stamps[OrgFinance::Shares].at || !strcmp(finance.supply, "0")) return tr(STR_POA_MISSING);
  const unsigned percent = finance.share / 100;
  if (!percent && strcmp(finance.member, "0")) return "<0.01%";
  const unsigned frac = percent % 100;
  snprintf(text, size, frac ? "%u.%02u%%" : "%u%%", percent / 100, frac);
  return text;
}

const char* shareBalance(const OrgFinance& finance, const char* balance) {
  return finance.stamps[OrgFinance::Shares].at ? balance : tr(STR_POA_MISSING);
}

void shareBalances(char* text, size_t size, const OrgFinance& finance) {
  snprintf(text, size, tr(STR_POA_SHARE_BALANCES_FORMAT), shareBalance(finance, finance.member),
           shareBalance(finance, finance.supply));
}
}  // namespace

struct PoaStatsActivity::Layout {
  Rect header{};
  Rect body{};
  Rect footer{};
  int card = 0;
  int protocolExtra = 0;
  int rowHeight = 0;
  int listHeight = 0;
  int listTop = 0;
  int rowsPerSheet = 1;
  Rect identity{};
  Rect about{};
  Rect treasury{};
  Rect review{};
  int orgNameAdvance = 0;
  bool longTitle = false;
  int balanceMode = 0;
  int balancesY = 0;
  int financeStatusY = 0;
  int governanceY = 0;
  int proposalsY = 0;
  int proposalsTop = 0;
  int orgLinks = 0;
  int shareX = 0;
  const char* cashState = "";
  const char* shareState = "";
  int rowOffset = 0;
  int orgHeading = 0;
  unsigned preview = 0;
  unsigned totalOrgs = 0;
  bool touch = false;
  bool wide = false;

  [[gnu::noinline]] Rect row(int y, int height) const { return Rect{body.x, y, body.width, height}; }
  [[gnu::noinline]] int sheet(int focus) const { return focus < orgLinks ? 0 : (focus + rowOffset) / rowsPerSheet; }
  [[gnu::noinline]] int start(int sheet) const { return sheet ? sheet * rowsPerSheet - rowOffset : 0; }
  [[gnu::noinline]] Rect list(int i, int sheet = 0) const {
    if (orgLinks && !sheet) {
      if (i < orgLinks) {
        if (about.width && !i) return about;
        return i == bool(about.width) ? treasury : review;
      }
      return row(proposalsTop + (i - orgLinks) * listHeight, listHeight - 5);
    }
    return row(listTop + i * listHeight, listHeight - 5);
  }
  [[gnu::noinline]] Rect overview(unsigned i) const {
    if (wide && i < 2) {
      const int half = (body.width - 12) / 2;
      return Rect{body.x + int(i) * (half + 12), body.y, half, card + protocolExtra};
    }
    if (!i) return row(body.y, card + protocolExtra);
    if (i == 1) return row(body.y + card + protocolExtra + 10, card);
    if (i < 2 + preview + (totalOrgs > preview)) {
      return row(orgHeading + 28 + int(i - 2) * rowHeight, rowHeight - 3);
    }
    return footer;
  }
};

namespace {
const char* descriptionLine(const GfxRenderer& renderer, const char* text, int width, char (&line)[192]) {
  if (*text == poa_stats::SubmittedWorkMarker) {
    snprintf(line, sizeof(line), "%s", tr(STR_POA_SUBMITTED));
    return text + 1;
  }
  while (*text == ' ') ++text;
  size_t n = 0;
  while (n < sizeof(line) - 1 && text[n] && text[n] != '\n') ++n;
  if (n) n = std::max(1, utf8SafeTruncateBuffer(text, n));
  memcpy(line, text, n);
  line[n] = 0;
  if (const size_t overflow = renderer.getTextOverflowPrefix(kBody, line, n, width)) {
    // Try the boundary from the renderer first. Bidirectional text can
    // require a search because the helper tests the entire window at once.
    size_t low = 0, high = overflow - 1;
    for (size_t probe = high; low < high; probe = (low + high + 1) / 2) {
      const size_t end = utf8SafeTruncateBuffer(line, probe);
      line[end] = 0;
      const bool fits = renderer.getTextWidth(kBody, line) <= width;
      line[end] = text[end];
      if (fits)
        low = probe;
      else
        high = probe - 1;
    }
    n = utf8SafeTruncateBuffer(line, low);
    if (!n) {
      const auto* next = reinterpret_cast<const unsigned char*>(text);
      utf8NextCodepoint(&next);
      n = reinterpret_cast<const char*>(next) - text;
    }
  }
  if (text[n] && text[n] != '\n' && text[n] != ' ') {
    const size_t space = std::string_view(line, n).rfind(' ');
    if (space != std::string_view::npos) n = space;
  }
  text += n;
  while (n && line[n - 1] == ' ') --n;
  line[n] = 0;
  while (*text == ' ') ++text;
  if (*text == '\n') ++text;
  return text;
}
}  // namespace

void PoaStatsActivity::loadPageDetail() {
  detailPages = 1;
  detailOffsets[0] = 0;
  detailNow = readingDetail() ? trustedtime::trustedNow() : 0;
  const auto page = view().page;
  const auto item = view().item;
  if (page == Page::Review) reviewLoaded = 0;
  if ((page != Page::Org && page != Page::Review && !readingDetail()) || !persisted[item.chain] || slot[item.chain] < 0) {
    detail.reset();
    return;
  }
  if (page == Page::Review && !reviewItems(cached[item.chain].orgs[item.org])) {
    detail.reset();
    return;
  }
  const bool haveAbout = page == Page::About && detail && detail->entry == AboutEntry;
  if (!detail) detail = makeUniqueNoThrow<poa_stats::Detail>();
  if (!detail) {
    LOG_ERR(kTag, "Cannot allocate %u-byte description reader", unsigned(sizeof(poa_stats::Detail)));
    return;
  }
  unsigned entry = AboutEntry;
  if (page == Page::Task) entry = TaskEntry + item.entry;
  if (page == Page::Vote) entry = VoteEntry + item.entry;
  if (page == Page::Ballot) entry = BallotEntry + item.entry;
  const auto& data = cached[item.chain];
  const auto load = [&](unsigned index) {
    return loadDetail(item.chain, slot[item.chain], item.org, index, data.protocol.block, detailIndex[item.chain],
                      *detail);
  };
  if (page == Page::Review) {
    const unsigned count = reviewItems(data.orgs[item.org]);
    for (uint8_t ordinal = 0; ordinal < count; ++ordinal) {
      if (!load(ReviewEntry + ordinal)) continue;
      const auto* end = strchr(detail->text, '\n');
      auto& row = reviewRows[reviewLoaded];
      if (!end || size_t(end - detail->text) >= sizeof(row.title)) continue;
      const auto size = end - detail->text;
      memcpy(row.title, detail->text, size);
      row.title[size] = 0;
      row.ordinal = ordinal;
      ++reviewLoaded;
    }
    detail.reset();
    return;
  }
  if (page == Page::ReviewTask) entry = ReviewEntry + item.entry;
  if (!haveAbout && !load(entry)) {
    detail.reset();
    return;
  }
  if (!readingDetail()) return;
  if (page == Page::ReviewTask) {
    const auto* start = strchr(detail->text, '\n');
    if (!start || size_t(start - detail->text) >= sizeof(reviewRows[0].title)) {
      detail.reset();
      return;
    }
    memmove(detail->text, start + 1, strlen(start + 1) + 1);
  }
  const auto l = layout();
  const int step = renderer.getLineHeight(kBody) + 3;
  const char* cursor = detail->text;
  const int bottom = l.footer.y - (detail->clipped ? renderer.getLineHeight(kSmall) + 4 : 0);
  int lines = std::max(1, (bottom - detailHeader(l, false, true)) / step);
  const int nextLines = std::max(1, (bottom - detailHeader(l, false, false)) / step);
  char line[192];
  while (*cursor) {
    cursor = descriptionLine(renderer, cursor, l.body.width, line);
    if (--lines != 0 || !*cursor) continue;
    if (detailPages == detailOffsets.size()) {
      detail->clipped = true;
      break;
    }
    detailOffsets[detailPages++] = cursor - detail->text;
    lines = nextLines;
  }
  if constexpr (DetailedTrace)
    LOG_DBG(kTag, "Description detail entry=%u bytes=%u pages=%u clipped=%u", entry, unsigned(strlen(detail->text)),
            unsigned(detailPages), unsigned(detail->clipped));
}

int PoaStatsActivity::detailHeader(const Layout& l, bool draw, bool first) const {
  const auto& current = view();
  const auto& org = cached[current.item.chain].orgs[current.item.org];
  const auto page = current.page;
  const bool reviewTask = page == Page::ReviewTask;
  const auto& task = org.tasks[page == Page::Task ? current.item.entry : 0];
  const auto& ballot = org.ballots[page == Page::Ballot ? current.item.entry : 0];
  const auto& vote = org.votes[page == Page::Vote ? current.item.entry : 0];
  const char* title = reviewTask            ? reviewRows[current.item.reviewRow].title
                      : page == Page::Task     ? taskName(task)
                      : page == Page::Ballot ? ballotName(ballot)
                      : page == Page::Vote   ? voteName(vote)
                                             : orgName(org);
  if (!*title) title = tr(STR_POA_UNTITLED_TASK);
  const int small = renderer.getLineHeight(kSmall);
  int y = l.body.y;
  if (!first) return y;
  const int step = renderer.getLineHeight(kHeading);
  if (renderer.getTextWidth(kHeading, title, EpdFontFamily::BOLD) <= l.body.width) {
    if (draw) renderer.drawText(kHeading, l.body.x, y, title, true, EpdFontFamily::BOLD);
    y += step;
  } else {
    for (const auto& line : renderer.wrappedText(kHeading, title, l.body.width, 3, EpdFontFamily::BOLD)) {
      if (draw) renderer.drawText(kHeading, l.body.x, y, line.c_str(), true, EpdFontFamily::BOLD);
      y += step;
    }
  }
  y += 7;
  const auto indexed = coverageBaseline(current.item.chain);
  const auto latest = std::max(cached[Arbitrum].protocol.indexedAt, cached[Gnosis].protocol.indexedAt);
  const uint32_t at = reviewTask             ? org.reviewAt
                      : page == Page::Task     ? org.tasksAt
                      : page == Page::Ballot ? org.ballotsAt
                      : page == Page::Vote   ? org.governanceAt
                                             : org.historyAt;
  const auto now = detailNow;
  const auto state = coverage(at, indexed, latest);
  const auto pair = [&](const char* label, const char* value) {
    if (draw) drawPair(renderer, l.body, kSmall, y, label, value);
    y += small + 5;
  };
  const auto date = [&](StrId label, uint32_t epoch) {
    if (!epoch) return;
    if (draw) drawDate(renderer, l.body, y, label, epoch, now, at);
    y += small + 5;
  };
  if (page == Page::Task || reviewTask) {
    pair(orgName(org), reviewTask ? tr(STR_POA_SUBMITTED) : taskStatus(task));
    if (detail) {
      if (detail->project[0]) pair(tr(STR_POA_PROJECT), detail->project);
      if (detail->payout[0]) {
        char payout[102];
        snprintf(payout, sizeof(payout), "%s %s", detail->payout,
                 detail->symbol[0] ? detail->symbol : tr(STR_POA_SHARES));
        pair(tr(STR_POA_PAYOUT), payout);
      }
      if (detail->bounty[0] == ChainScopedBounty) {
        if (detail->unknownBounty) {
          if (draw) {
            char raw[128];
            snprintf(raw, sizeof(raw), tr(STR_POA_BOUNTY_RAW_FORMAT), detail->bounty + 1);
            drawLine(renderer, l.body, kSmall, y, raw);
          }
          y += small + 6;
        } else {
          pair(tr(STR_POA_BOUNTY), detail->bounty + 1);
        }
      }
      if (!reviewTask && task.state == TaskState::Assigned)
        date(detail->hardDate ? StrId::STR_POA_HARD_DEADLINE_FORMAT : StrId::STR_POA_SOFT_DEADLINE_FORMAT,
             detail->date);
    }
    if (!reviewTask && task.projectDeleted) pair(tr(STR_POA_TASK_PROJECT_DELETED), "");
  } else if (page == Page::Ballot) {
    pair(orgName(org), modeName(ballot.mode));
  } else if (page == Page::Vote) {
    const auto stage = vote.stage;
    const bool atSnapshot = now < at || now - at > kDay || *state || voteWindowPassed(vote, now);
    const char* status = voteStatus(stage);
    if (stage == VoteStage::Open) {
      status = atSnapshot ? tr(STR_POA_OPEN_AS_OF) : "";
    } else if (stage == VoteStage::Scheduled && atSnapshot) {
      status = tr(STR_POA_SCHEDULED_AS_OF);
    }
    pair(modeName(vote.mode), status);
    if (stage == VoteStage::Open && !atSnapshot) date(StrId::STR_POA_CLOSES_AT_FORMAT, vote.endAt);
    if (stage == VoteStage::Scheduled && !atSnapshot) date(StrId::STR_POA_OPENS_AT_FORMAT, vote.startAt);
    pair(vote.ballot == Ballot::Cast     ? tr(STR_POA_BALLOT_CAST)
         : vote.ballot == Ballot::Uncast ? tr(STR_POA_BALLOT_UNCAST)
                                         : tr(STR_POA_BALLOT_UNKNOWN),
         "");
  } else {
    if (org.historyAt) {
      if (draw) {
        char participation[96];
        snprintf(participation, sizeof(participation), tr(STR_POA_ORG_PARTICIPATION_FORMAT),
                 static_cast<unsigned long long>(org.votesCast), static_cast<unsigned long long>(org.completed));
        drawLine(renderer, l.body, kSmall, y, participation);
      }
      y += small + 6;
    }
  }
  if (at && *state) pair(state, "");
  if (page == Page::About && org.roles && !at) pair(tr(STR_POA_PARTIAL_DATA), "");
  if (detail && detail->submission && !reviewTask) pair(tr(STR_POA_SUBMISSION_DESCRIPTION), "");
  return y + 9;
}

void PoaStatsActivity::drawDescription(const Layout& l, int y) const {
  if (!detail || !detail->text[0]) {
    drawLine(renderer, l.body, kBody, y, tr(STR_POA_NO_DESCRIPTION));
    return;
  }
  const auto sheet = view().sheet;
  const char* cursor = detail->text + detailOffsets[sheet];
  const char* end = sheet + 1 < detailPages ? detail->text + detailOffsets[sheet + 1] : nullptr;
  const int step = renderer.getLineHeight(kBody) + 3;
  char line[192];
  const int bottom = l.footer.y - (detail->clipped ? renderer.getLineHeight(kSmall) + 4 : 0);
  while (*cursor && cursor != end && (end || y + step <= bottom)) {
    cursor = descriptionLine(renderer, cursor, l.body.width, line);
    renderer.drawText(kBody, l.body.x, y, line);
    y += step;
  }
  if (!end && (detail->clipped || *cursor))
    drawLine(renderer, l.body, kSmall, l.footer.y - renderer.getLineHeight(kSmall), tr(STR_POA_DESCRIPTION_CLIPPED));
}

PoaStatsActivity::Layout PoaStatsActivity::layout() const {
  Layout l;
  l.touch = mappedInput.hasTouch();
  l.header = l.touch ? TouchHeaderBackButton::compactHeaderRect(renderer)
                     : TouchHeaderBackButton::standardHeaderRect(renderer);
  l.wide = renderer.getScreenWidth() > renderer.getScreenHeight();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, !l.touch, false);
  const int top = l.header.y + l.header.height + (l.wide ? 8 : 16);
  const int height = l.touch ? 43 : 31;
  l.footer = Rect{safe.x + kMargin, safe.y + safe.height - height - 9, safe.width - 2 * kMargin, height};
  l.body = Rect{l.footer.x, top, l.footer.width, l.footer.y - top - 8};
  const int small = renderer.getLineHeight(kSmall);
  const int body = renderer.getLineHeight(kBody);
  const int heading = renderer.getLineHeight(kHeading);
  l.card = std::max({body + heading + small + 25, body + 3 * small + 20, std::min(122, l.body.height / 5)});
  l.rowHeight = std::max(body + 10, std::min(53, l.body.height / 10));
  l.protocolExtra = l.wide && view().page != Page::Overview ? 0 : heading + small + 8;
  l.orgHeading = l.body.y + (l.wide ? l.card : 2 * l.card) + l.protocolExtra + (l.wide ? 12 : 32);
  l.totalOrgs = itemCount(Page::Organizations);
  const int room = std::max(1, (l.footer.y - l.orgHeading - 28 - 2 * small - 12) / l.rowHeight);
  l.preview = std::min<unsigned>(3, std::min<int>(l.totalOrgs, room));
  if (l.totalOrgs > l.preview && int(l.preview) == room) --l.preview;

  l.listHeight = std::max(54, body + small + 20);
  l.listTop = l.body.y + small + 17;
  if (view().page == Page::Org) {
    const auto item = view().item;
    const auto& data = cached[item.chain];
    const auto& org = data.orgs[item.org];
    const auto& finance = data.finance[item.org];
    const bool about = view().hasAbout;
    const bool hasReview = reviewCount(org) != 0;
    l.orgLinks = 1 + about + hasReview;
    char text[88];
    const int font = uiScaleSpec().titleFontId;
    l.orgNameAdvance = renderer.getTextAdvanceX(font, orgName(org), kBold);
    orgChainSuffix(text, sizeof(text), item.chain);
    const int headerRoom = l.header.width - (l.touch ? 70 : 100);
    l.longTitle = l.orgNameAdvance + renderer.getTextWidth(font, text) > headerRoom;
    int identityY = l.body.y;
    if (l.longTitle) identityY += 2 * heading + small + 7;
    l.identity = l.row(identityY, small);
    if (about) {
      const int width = std::min(l.body.width / 3, renderer.getTextWidth(kSmall, tr(STR_POA_ABOUT), kBold) + 30);
      l.about = Rect{l.body.x + l.body.width - width, identityY - 6, width, small + 12};
      l.identity.width -= width + 8;
    }
    orgRole(text, sizeof(text), org);
    if (renderer.getTextWidth(kSmall, text) > l.identity.width) l.identity.height += small;
    const int half = l.body.width / 2;
    formatFinanceCash(text, sizeof(text), finance.nano[OrgFinance::Held], finance.stamps[OrgFinance::Pots].at);
    l.shareX = l.body.x + std::max(half, renderer.getTextWidth(kSmall, text, kBold) + kOrgGap);
    const int top = identityY + l.identity.height + 16;
    const auto base = data.protocol.indexedAt + (status[item.chain] == Status::Failed);
    const auto now = trustedtime::trustedNow();
    l.cashState = financeCoverage(finance.stamps[OrgFinance::Pots], data.protocol.block, base, now);
    l.shareState = financeCoverage(finance.stamps[OrgFinance::Shares], data.protocol.block, base, now);
    l.financeStatusY = top + small + heading + 6;
    l.treasury = Rect{l.body.x, top - 5, l.shareX - l.body.x - kOrgGap,
                      l.financeStatusY - top + 9 + (*l.cashState ? small : 0)};
    shareBalances(text, sizeof(text), finance);
    const int balanceWidth = renderer.getTextWidth(kSmall, text);
    l.balanceMode = balanceWidth > l.body.width ? 2 : balanceWidth > l.body.x + l.body.width - l.shareX;
    l.balancesY = l.financeStatusY + ((*l.shareState || (l.balanceMode && *l.cashState)) ? small : 0);
    l.governanceY = l.balancesY + (l.balanceMode == 2 ? 2 : 1) * small + 14;
    l.review = Rect{l.body.x + half, l.governanceY - 6, l.body.width - half, body + small + 10};
    l.proposalsY = l.governanceY + body + small + 17;
    l.proposalsTop = l.proposalsY + body + 3;
    l.listTop = identityY + l.identity.height + body + 24;
    l.listHeight = (l.wide ? body : 2 * body) + small + 18;
    const int firstRows = std::max(0, (l.footer.y - l.proposalsTop) / l.listHeight);
    l.rowsPerSheet = std::max(1, (l.footer.y - l.listTop) / l.listHeight);
    l.rowOffset = l.rowsPerSheet - firstRows - l.orgLinks;
  } else {
    if (view().page == Page::Review) {
      l.listTop += small + 5;
      l.listHeight = 2 * body + small + 12;
    }
    l.rowsPerSheet = std::max(1, (l.footer.y - l.listTop - 12) / l.listHeight);
  }
  return l;
}

std::size_t PoaStatsActivity::itemCount(Page page) const {
  size_t count = 0;
  for (const auto& chain : cached) {
    if (page == Page::Organizations) {
      count += chain.orgCount;
      continue;
    }
    for (unsigned i = 0; i < chain.orgCount; ++i) {
      const auto& org = chain.orgs[i];
      if (!org.roles) continue;
      if (page == Page::Tasks && org.tasksAt) count += std::min<unsigned>(org.taskCount, TaskLimit);
      if (page == Page::Ballots && org.ballotsAt) count += org.ballotItems;
    }
  }
  return count;
}

PoaStatsActivity::Item PoaStatsActivity::itemAt(Page page, size_t index) const {
  for (auto chain : {Arbitrum, Gnosis}) {
    for (uint8_t i = 0; i < cached[chain].orgCount; ++i) {
      const auto& org = cached[chain].orgs[i];
      size_t count = 1;
      if (page == Page::Tasks) count = org.roles && org.tasksAt ? std::min<unsigned>(org.taskCount, TaskLimit) : 0;
      if (page == Page::Ballots) count = org.roles && org.ballotsAt ? org.ballotItems : 0;
      if (index < count) return {chain, i, static_cast<uint8_t>(index)};
      index -= count;
    }
  }
  return {};
}

bool PoaStatsActivity::reviewNeedsRefresh() const {
  const auto item = view().item;
  const auto& org = cached[item.chain].orgs[item.org];
  if (org.reviewAt && !reviewCount(org) && !(org.reviewCount & ReviewBounded)) return false;
  return reviewLoaded == 0 || reviewLoaded < reviewItems(org);
}

uint8_t PoaStatsActivity::selectableCount(const Layout& l) const {
  switch (view().page) {
    case Page::Overview:
      return 3 + l.preview + (l.totalOrgs > l.preview);
    case Page::Profile:
      return 3;
    case Page::Organizations:
    case Page::Tasks:
    case Page::Ballots:
      return itemCount(view().page);
    case Page::Review:
      return reviewLoaded + reviewNeedsRefresh();
    case Page::Org: {
      return l.orgLinks + cached[view().item.chain].orgs[view().item.org].voteItems;
    }
    default:
      return 0;
  }
}

uint8_t PoaStatsActivity::sheetCount(const Layout& l) const {
  if (view().page == Page::Protocol) return 3;
  if (readingDetail()) return detailPages;
  if (view().page == Page::Organizations || view().page == Page::Tasks || view().page == Page::Ballots ||
      view().page == Page::Org || view().page == Page::Review) {
    return 1 + l.sheet(std::max(0, int(selectableCount(l)) - 1));
  }
  return 1;
}

void PoaStatsActivity::open(Page page, Item item) {
  if (size_t(depth + 1) >= views.size()) return;
  {
    RenderLock lock(*this);
    views[++depth] = {page, 0, 0, item};
    loadPageDetail();
    if (page == Page::Org) {
      auto& current = views[depth];
      current.hasAbout = detail || cached[item.chain].orgs[item.org].historyAt;
      current.focus = current.hasAbout;
    }
  }
  if constexpr (DetailedTrace) {
    LOG_DBG(kTag, "Dashboard page %u (chain %u, org %u, item %u)", unsigned(page), unsigned(item.chain),
            unsigned(item.org), unsigned(item.entry));
    if (page == Page::Vote) {
      const auto& vote = cached[item.chain].orgs[item.org].votes[item.entry];
      LOG_DBG(kTag, "Vote detail mode=%u stage=%u ballot=%u", unsigned(vote.mode), unsigned(vote.stage),
              unsigned(vote.ballot));
    }
  }
  requestUpdate();
}

[[gnu::noinline]] void PoaStatsActivity::activate(unsigned index) {
  switch (view().page) {
    case Page::Overview: {
      const auto l = layout();
      if (index == 0)
        open(Page::Protocol, {});
      else if (index == 1)
        open(Page::Profile, {});
      else if (index < 2 + l.preview)
        open(Page::Org, itemAt(Page::Organizations, index - 2));
      else if (index == 2 + l.preview && l.totalOrgs > l.preview)
        open(Page::Organizations, {});
      else
        startRefresh();
      break;
    }
    case Page::Profile:
      open(index == 0 ? Page::Tasks : index == 1 ? Page::Ballots : Page::Organizations, {});
      break;
    case Page::Organizations:
      open(Page::Org, itemAt(Page::Organizations, index));
      break;
    case Page::Tasks:
      open(Page::Task, itemAt(Page::Tasks, index));
      break;
    case Page::Ballots:
      open(Page::Ballot, itemAt(Page::Ballots, index));
      break;
    case Page::Org: {
      auto item = view().item;
      const unsigned finance = view().hasAbout;
      if (index <= finance) {
        open(index == finance ? Page::Finance : Page::About, item);
      } else {
        const bool hasReview = reviewCount(cached[item.chain].orgs[item.org]) != 0;
        if (hasReview && index == finance + 1) {
          open(Page::Review, item);
        } else {
          item.entry = index - finance - hasReview - 1;
          open(Page::Vote, item);
        }
      }
      break;
    }
    case Page::Review: {
      if (index == reviewLoaded) {
        startRefresh();
        break;
      }
      auto item = view().item;
      item.entry = reviewRows[index].ordinal;
      item.reviewRow = index;
      open(Page::ReviewTask, item);
      break;
    }
    default:
      break;
  }
}

void PoaStatsActivity::moveFocus(int delta, int count) {
  if (count < 2) return;
  const int next = (view().focus + delta + count) % count;
  {
    RenderLock lock(*this);
    views[depth].focus = next;
  }
  requestUpdate();
}

void PoaStatsActivity::moveSheet(int delta) {
  const auto l = layout();
  const int count = sheetCount(l);
  if (count < 2) return;
  {
    RenderLock lock(*this);
    auto& current = views[depth];
    if (current.page == Page::Protocol || readingDetail())
      current.sheet = (current.sheet + delta + count) % count;
    else
      current.focus = l.start((l.sheet(current.focus) + delta + count) % count);
  }
  if (DetailedTrace && view().page == Page::Protocol) LOG_DBG(kTag, "Protocol sheet %u", unsigned(view().sheet));
  requestUpdate();
}

void PoaStatsActivity::collectRefresh() {
  releaseWorker();
  releaseWifi();
  if (phase == Phase::Cancelling) {
    incoming.reset();
    {
      RenderLock lock(*this);
      phase = Phase::Idle;
    }
    requestUpdate();
    return;
  }
  uint8_t committed = 0;
  for (auto chain : {Arbitrum, Gnosis}) {
    if ((staged & (1 << chain)) && saveChain(chain, (*incoming)[chain], slot[chain], sequence[chain]))
      committed |= 1 << chain;
  }
  {
    RenderLock lock(*this);
    const auto reviewItem = view().item;
    char reviewOrgId[sizeof(Org::id)]{};
    if (view().page == Page::Review) {
      memcpy(reviewOrgId, cached[reviewItem.chain].orgs[reviewItem.org].id, sizeof(reviewOrgId));
    }
    for (auto chain : {Arbitrum, Gnosis}) {
      if (committed & (1 << chain)) {
        cached[chain] = (*incoming)[chain];
        persisted[chain] = true;
        detailIndex[chain] = {};
        status[chain] = Status::Refreshed;
      } else {
        status[chain] = Status::Failed;
      }
    }
    cacheWriteFailed = committed != updatedChains;
    phase = Phase::Idle;
    views[0].focus = 0;
    if (view().page == Page::Review) {
      const auto& chain = cached[reviewItem.chain];
      uint8_t org = 0;
      while (org < chain.orgCount && strcmp(chain.orgs[org].id, reviewOrgId) != 0) ++org;
      if (org == chain.orgCount) {
        depth = 0;
      } else {
        // Keep the parent list pointed at the same organization across a refresh.
        for (uint8_t i = 1; i <= depth; ++i) {
          if (views[i].page == Page::Organizations) {
            views[i].focus = org + (reviewItem.chain == Gnosis ? cached[Arbitrum].orgCount : 0);
          } else if (views[i].page == Page::Org || views[i].page == Page::Review) {
            views[i].item.org = org;
            views[i].focus = views[i].sheet = 0;
          }
        }
        loadPageDetail();
      }
    }
  }
  incoming.reset();
  if constexpr (DetailedTrace) {
    const auto profile = totals(cached);
    LOG_INF(kTag, "Profile totals organizations=%llu claimed=%llu ballots=%llu completed=%llu",
            static_cast<unsigned long long>(profile.members.value),
            static_cast<unsigned long long>(profile.tasks.value), static_cast<unsigned long long>(profile.votes.value),
            static_cast<unsigned long long>(profile.completed.value));
  }
  requestUpdate();
}

void PoaStatsActivity::goBack() {
  if (phase == Phase::Fetching) {
    cancelled.store(true);
    {
      RenderLock lock(*this);
      phase = Phase::Cancelling;
    }
    requestUpdate();
  } else if (phase == Phase::Idle) {
    if (!depth) {
      finish();
      return;
    }
    {
      RenderLock lock(*this);
      const bool returningFromAbout = view().page == Page::About;
      --depth;
      if (!returningFromAbout) detail.reset();
    }
    if constexpr (DetailedTrace)
      LOG_DBG(kTag, "Dashboard back to page %u focus %u", unsigned(view().page), unsigned(view().focus));
    requestUpdate();
  }
}

bool PoaStatsActivity::handleHomeGesture() {
  goBack();
  return true;
}

void PoaStatsActivity::loop() {
  using Button = MappedInputManager::Button;
  using Swipe = MappedInputManager::SwipeDir;
  const bool touch = mappedInput.hasTouch();
  int x = 0, y = 0;
  const bool tapped = touch && mappedInput.wasScreenTapped(x, y);
  const auto hit = [x, y](Rect r) { return x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height; };
  if (mappedInput.wasReleased(Button::Back) ||
      (tapped && hit(TouchHeaderBackButton::layout(TouchHeaderBackButton::compactHeaderRect(renderer)).touchRect))) {
    goBack();
    return;
  }
  if (worker && done.load()) {
    collectRefresh();
    return;
  }
  if (phase != Phase::Idle) return;
  const bool prev = mappedInput.wasReleased(Button::Up) || mappedInput.wasReleased(Button::Left) ||
                    mappedInput.wasReleased(Button::PageBack);
  const bool next = mappedInput.wasReleased(Button::Down) || mappedInput.wasReleased(Button::Right) ||
                    mappedInput.wasReleased(Button::PageForward);
  if (prev || next) {
    if (view().page == Page::Protocol || readingDetail())
      moveSheet(prev ? -1 : 1);
    else
      moveFocus(prev ? -1 : 1, selectableCount(layout()));
    return;
  }
  if (mappedInput.wasReleased(Button::Confirm)) {
    const auto count = selectableCount(layout());
    if (count)
      activate(std::min<unsigned>(view().focus, count - 1));
    else if (view().page == Page::Protocol || readingDetail())
      moveSheet(1);
    return;
  }
  if (!touch) return;
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == Swipe::Left || swipe == Swipe::Right || swipe == Swipe::Up || swipe == Swipe::Down) {
    moveSheet(swipe == Swipe::Left || swipe == Swipe::Up ? 1 : -1);
    return;
  }
  if (!tapped) return;
  const auto l = layout();
  const unsigned selectable = selectableCount(l);
  if (view().page == Page::Overview) {
    for (unsigned i = 0; i < selectable; ++i) {
      if (hit(l.overview(i))) {
        activate(i);
        return;
      }
    }
  } else if (view().page == Page::Profile) {
    for (unsigned i = 0; i < 3; ++i) {
      if (hit(l.list(i))) {
        activate(i);
        return;
      }
    }
  } else {
    const int sheet = l.sheet(view().focus);
    const unsigned start = l.start(sheet);
    const unsigned end = std::min<unsigned>(l.start(sheet + 1), selectable);
    for (unsigned i = start; i < end; ++i) {
      if (hit(l.list(i - start, sheet))) {
        {
          RenderLock lock(*this);
          views[depth].focus = i;
        }
        activate(i);
        return;
      }
    }
    if (sheetCount(l) > 1) {
      const int width = l.footer.width / 3;
      if (hit(Rect{l.footer.x, l.footer.y, width, l.footer.height}))
        moveSheet(-1);
      else if (hit(Rect{l.footer.x + l.footer.width - width, l.footer.y, width, l.footer.height}))
        moveSheet(1);
    }
  }
}

uint32_t PoaStatsActivity::coverageBaseline(Chain chain) const {
  const auto other = chain == Arbitrum ? Gnosis : Arbitrum;
  const auto indexed = cached[chain].protocol.indexedAt;
  // A chain retained after a partial refresh can lag even when its own sections agree.
  return indexed + (status[chain] == Status::Failed && status[other] == Status::Refreshed);
}

void PoaStatsActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const auto l = layout();
  const auto& current = view();
  const auto page = current.page;
  const auto& data = cached[current.item.chain];
  const auto& org = data.orgs[current.item.org];
  const int small = renderer.getLineHeight(kSmall);
  const int body = renderer.getLineHeight(kBody);
  const int heading = renderer.getLineHeight(kHeading);
  const unsigned selectable = selectableCount(l);
  const auto now = trustedtime::trustedNow();
  const auto latest = std::max(cached[Arbitrum].protocol.indexedAt, cached[Gnosis].protocol.indexedAt);
  const auto& finance = data.finance[current.item.org];
  const auto financeBaseline = data.protocol.indexedAt + (status[current.item.chain] == Status::Failed);
  const char* overviewStatus = "";
  constexpr StrId titles[] = {
      StrId::STR_POA_STATS,       StrId::STR_POA_PROTOCOL,    StrId::STR_POA_PROFILE,
      StrId::STR_POA_MY_ORGS,     StrId::STR_POA_MY_TASKS,    StrId::STR_POA_MY_BALLOTS,
      StrId::STR_POA_UNNAMED_ORG, StrId::STR_POA_TASK_DETAIL, StrId::STR_POA_BALLOT_DETAIL,
      StrId::STR_POA_UNNAMED_ORG, StrId::STR_POA_ABOUT,       StrId::STR_POA_FINANCE,
      StrId::STR_POA_REVIEW,      StrId::STR_POA_REVIEW,
  };
  const auto title = page == Page::Org && l.longTitle ? ""
                   : page == Page::Org || page == Page::Vote ? orgName(org)
                                                             : I18N.get(titles[unsigned(page)]);
  if (l.touch)
    TouchHeaderBackButton::draw(renderer, l.header, title, false, page == Page::Org ? 10 : 0);
  else
    GUI.drawHeader(renderer, l.header, title);
  if (page == Page::Org && !l.longTitle) {
    const int font = uiScaleSpec().titleFontId;
    int x = l.header.x + 12;
    int y = l.header.y + UITheme::getInstance().getMetrics().batteryBarHeight + 3;
    if (l.touch) {
      const auto back = TouchHeaderBackButton::layout(l.header, TouchHeaderBackButton::TITLE_VERTICAL_OFFSET);
      x = back.titleX;
      y = back.iconRect.y + std::max(0, (back.iconRect.height - renderer.getLineHeight(font)) / 2);
    }
    char suffix[88];
    orgChainSuffix(suffix, sizeof(suffix), current.item.chain);
    renderer.drawText(font, x + l.orgNameAdvance, y, suffix);
  }
  const auto focused = [this, &l](unsigned i) { return !l.touch && view().focus == i; };

  if (page == Page::Overview) {
    const auto profile = totals(cached);
    const auto work = workTotals(cached);
    const StrId personalLabels[] = {StrId::STR_POA_CLAIMED_SHORT, StrId::STR_POA_VOTES_SHORT,
                                    StrId::STR_POA_COMPLETED_SHORT};
    const Total personal[] = {profile.tasks, profile.votes, profile.completed};
    for (unsigned i = 0; i < 2; ++i) {
      const auto card = l.overview(i);
      const auto inner = inset(card, 16);
      if (focused(i)) {
        renderer.drawRoundedRect(card.x, card.y, card.width, card.height, 2, 7, true);
        renderer.fillRect(card.x + 5, card.y + 8, 3, card.height - 16);
      } else {
        renderer.drawLine(inner.x, card.y + card.height - 1, inner.x + inner.width - 1, card.y + card.height - 1);
      }
      chevron(renderer, card.x + card.width - 15, card.y + 13 + body / 2);
      drawLine(renderer, inner, kBody, card.y + 10, i == 0 ? tr(STR_POA_PROTOCOL) : tr(STR_POA_PROFILE),
               EpdFontFamily::BOLD);
      const int metricY = card.y + (l.card + body - heading - small) / 2 + 4;
      const Rect metrics{inner.x, metricY, inner.width, 0};
      if (i == 0) {
        drawWorkTotals(renderer, metrics, work, l.protocolExtra);
      } else {
        drawProfileTotals(renderer, metrics, personalLabels, personal, l.wide ? l.protocolExtra : 0);
      }
    }

    char count[30];
    number(count, sizeof(count), profile.members);
    drawPair(renderer, l.body, kBody, l.orgHeading, tr(STR_POA_MY_ORGS), count, EpdFontFamily::BOLD);
    for (unsigned i = 0; i < l.preview; ++i) {
      const auto item = itemAt(Page::Organizations, i);
      const auto& entry = cached[item.chain].orgs[item.org];
      drawOrgRow(renderer, l.overview(i + 2), orgName(entry), chainName(item.chain), focused(i + 2));
    }
    if (l.totalOrgs > l.preview) {
      drawRow(renderer, l.overview(2 + l.preview), tr(STR_POA_ALL_ORGS), "", focused(2 + l.preview), kSmall);
    }

    char date[24], updated[56];
    const auto oldest = overviewUpdatedAt(cached, work.indexedAt);
    const auto updatedAt = oldest ? oldest : latest;
    if (updatedAt) {
      formatDate(date, sizeof(date), updatedAt, now);
      snprintf(updated, sizeof(updated), tr(STR_POA_UPDATED_FORMAT), date);
    } else {
      snprintf(updated, sizeof(updated), "%s", tr(STR_POA_NO_SNAPSHOT));
    }
    const bool anySaved = persisted[Arbitrum] || persisted[Gnosis];
    const bool coveragePartial = work.partial();
    if (status[Arbitrum] == Status::Failed && status[Gnosis] == Status::Failed) {
      overviewStatus = anySaved ? tr(STR_POA_FAILED_SAVED) : tr(STR_POA_FAILED);
    } else if (status[Arbitrum] == Status::Cached && status[Gnosis] == Status::Cached) {
      if (anySaved) {
        const bool partial = coveragePartial || isPartialRefresh(cached[Arbitrum]) || isPartialRefresh(cached[Gnosis]);
        if (partial) overviewStatus = tr(STR_POA_PARTIAL_DATA);
      }
    } else if (status[Arbitrum] == Status::Failed || status[Gnosis] == Status::Failed ||
               isPartialRefresh(cached[Arbitrum]) || isPartialRefresh(cached[Gnosis])) {
      overviewStatus = tr(STR_POA_PARTIAL_REFRESH);
    } else if (coveragePartial) {
      overviewStatus = tr(STR_POA_PARTIAL_DATA);
    }
    const int stamp = l.footer.y - small - 6;
    drawPair(renderer, l.body, kSmall, stamp, updated,
             updatedAt ? coverage(updatedAt, 0, std::max<int64_t>(latest, now)) : "", EpdFontFamily::REGULAR,
             EpdFontFamily::REGULAR);
    if (cacheWriteFailed) drawLine(renderer, l.body, kSmall, stamp - small - 3, tr(STR_POA_SAVE_FAILED));
  } else if (page == Page::Protocol) {
    const unsigned sheet = current.sheet;
    constexpr StrId names[] = {StrId::STR_POA_WORK, StrId::STR_POA_SOLIDARITY, StrId::STR_POA_OPERATIONS};
    drawLine(renderer, l.body, kHeading, l.body.y, I18N.get(names[sheet]), kBold);
    if (!sheet) {
      const auto work = workTotals(cached);
      const auto protocol = protocolTotals(cached);
      const int metricTop = l.body.y + heading + 20;
      drawWorkTotals(renderer, l.row(metricTop, 0), work, l.protocolExtra);
      const int detailTop = metricTop + heading + small + l.protocolExtra + 18;
      const Rect cashArea = l.wide ? Rect{l.body.x, detailTop, l.body.width / 2 - 12, 0} : l.body;
      const Rect adoption =
          l.wide ? Rect{l.body.x + l.body.width / 2 + 12, detailTop, l.body.width / 2 - 12, 0} : l.body;
      int y = detailTop;
      char cash[24];
      formatCash(cash, sizeof(cash), work.bounties);
      drawPair(renderer, cashArea, kSmall, y, tr(STR_POA_CASH_BOUNTIES), cash);
      y += small + 5;
      formatCash(cash, sizeof(cash), work.claims);
      drawPair(renderer, cashArea, kSmall, y, tr(STR_POA_CASH_CLAIMS), cash);
      y = l.wide ? detailTop : y + small + 18;
      drawMetric(renderer, adoption, kSmall, y, StrId::STR_POA_ORGANIZATIONS, protocol.orgs.available,
                 protocol.orgs.value, protocol.orgs.partial);
      y += small + 5;
      drawMetric(renderer, adoption, kSmall, y, StrId::STR_POA_WALLETS_SHORT, protocol.wallets.available,
                 protocol.wallets.value, protocol.wallets.partial);
      if (work.partial() || protocol.orgs.partial || protocol.wallets.partial)
        drawLine(renderer, adoption, kSmall, y + small + 14, tr(STR_POA_PARTIAL_DATA));
    } else {
      const int gap = l.wide ? 22 : 18;
      const int blockHeight = (sheet == 1 ? 4 : 3) * (small + 7) + 4;
      const int blockTop = l.body.y + heading + 20;
      const int width = l.wide ? (l.body.width - gap) / 2 : l.body.width;
      for (auto chain : {Arbitrum, Gnosis}) {
        const auto area = Rect{l.body.x + (l.wide ? int(chain) * (width + gap) : 0),
                               blockTop + (l.wide ? 0 : int(chain) * (blockHeight + gap)), width, blockHeight};
        renderer.drawLine(area.x, area.y - 7, area.x + area.width - 1, area.y - 7);
        drawProtocolChain(renderer, area, sheet, chain, cached[chain], coverageBaseline(chain), latest);
      }
    }
  } else if (page == Page::Profile) {
    const auto profile = totals(cached);
    drawLine(renderer, l.body, kSmall, l.body.y, tr(STR_POA_PROFILE_SCOPE));
    const auto completedY = l.list(2).y + l.listHeight + 12;
    auto completedRow = l.body;
    completedRow.x += 14;
    completedRow.width -= 42;
    drawMetric(renderer, completedRow, kSmall, completedY, StrId::STR_POA_COMPLETED_SHORT, profile.completed.available,
               profile.completed.value, profile.completed.partial);
    const Total counts[] = {profile.tasks, profile.votes, profile.members};
    constexpr StrId labels[] = {StrId::STR_POA_MY_TASKS, StrId::STR_POA_MY_BALLOTS, StrId::STR_POA_MY_ORGS};
    for (unsigned i = 0; i < 3; ++i) {
      char count[24];
      number(count, sizeof(count), counts[i]);
      drawRow(renderer, l.list(i), I18N.get(labels[i]), count, focused(i));
    }
    int y = completedY + body + 10;
    for (auto chain : {Arbitrum, Gnosis}) {
      const auto state = personalCoverage(cached[chain], coverageBaseline(chain), latest);
      if (!*state) continue;
      drawPair(renderer, l.body, kSmall, y, chainName(chain), state, EpdFontFamily::BOLD, EpdFontFamily::REGULAR);
      y += small + 7;
    }
    if (profile.members.partial || profile.tasks.partial || profile.votes.partial || profile.completed.partial) {
      y += 8;
      drawWrapped(renderer, l.body, kSmall, y, tr(STR_POA_PARTIAL_SCOPE), 2);
    }
  } else if (page == Page::Finance) {
    drawPair(renderer, l.body, kBody, l.body.y, orgName(org), chainName(current.item.chain));
    drawFinance(renderer, l.row(l.body.y + body + 20, 0), finance, data.protocol.block, financeBaseline, now, l.wide);
  } else if (page == Page::Organizations || page == Page::Tasks || page == Page::Ballots || page == Page::Org ||
             page == Page::Review) {
    const int sheet = l.sheet(current.focus);
    const unsigned start = l.start(sheet);
    const unsigned end = std::min<unsigned>(l.start(sheet + 1), selectable);
    if (page == Page::Org) {
      char text[88];
      if (l.longTitle) {
        int top = l.body.y;
        drawWrapped(renderer, l.body, kHeading, top, orgName(org), 2, kBold);
        drawLine(renderer, l.body, kSmall, top, chainName(current.item.chain));
      }
      orgRole(text, sizeof(text), org);
      int y = l.identity.y;
      if (l.identity.height > small)
        drawWrapped(renderer, l.identity, kSmall, y, text, 2);
      else
        drawLine(renderer, l.identity, kSmall, y, text);
      const auto open = org.openCount & 0x7f;
      const auto section = !open ? tr(STR_POA_LATEST_VOTE)
                          : open > org.voteItems ? tr(STR_POA_SOONEST_VOTE) : tr(STR_POA_OPEN_VOTES);
      if (!sheet) {
        if (l.about.width) {
          auto label = inset(l.about, 6);
          label.width -= 12;
          drawLine(renderer, label, kSmall, l.identity.y, tr(STR_POA_ABOUT), kBold);
          chevron(renderer, l.about.x + l.about.width - 4, l.identity.y + small / 2);
          if (focused(0)) renderer.drawRoundedRect(l.about.x, l.about.y, l.about.width, l.about.height, 1, 4, true);
        }
        const int half = l.body.width / 2;
        const Rect right{l.shareX, 0, l.body.x + l.body.width - l.shareX, 0};
        const auto& left = l.treasury;
        const int top = left.y + 5;
        if (focused(current.hasAbout))
          renderer.fillRect(left.x - 8, left.y + 4, 3, left.height - 8);
        auto label = left;
        label.width -= 16;
        const auto treasuryLabel = tr(STR_POA_ORG_CASH);
        drawLine(renderer, label, kSmall, top, treasuryLabel, kBold);
        chevron(renderer, left.x + std::min(label.width, renderer.getTextWidth(kSmall, treasuryLabel, kBold)) + 12,
                top + small / 2);
        drawLine(renderer, right, kSmall, top, tr(STR_POA_YOUR_SHARE));
        formatFinanceCash(text, sizeof(text), finance.nano[OrgFinance::Held], finance.stamps[OrgFinance::Pots].at);
        const int valueFont = renderer.getTextWidth(kHeading, text, kBold) > left.width ? kSmall : kHeading;
        drawLine(renderer, left, valueFont, top + small + 2, text, kBold);
        const auto percent = sharePercent(text, sizeof(text), finance);
        drawLine(renderer, right, kHeading, top + small + 2, percent, kBold);
        drawLine(renderer, left, kSmall, l.financeStatusY, l.cashState);
        drawLine(renderer, right, kSmall, l.financeStatusY, l.shareState);
        y = l.balancesY;
        shareBalances(text, sizeof(text), finance);
        if (l.balanceMode == 2) {
          drawPair(renderer, l.body, kSmall, y, tr(STR_POA_YOUR_SHARES), shareBalance(finance, finance.member));
          drawPair(renderer, l.body, kSmall, y + small, tr(STR_POA_TOTAL_SHARES), shareBalance(finance, finance.supply));
        } else {
          drawLine(renderer, l.balanceMode ? l.body : right, kSmall, y, text);
        }
        y = l.governanceY;
        renderer.drawLine(l.body.x, y - 9, l.body.x + l.body.width - 1, y - 9);
        const auto baseline = coverageBaseline(current.item.chain);
        const Rect counts{l.body.x, y, half - kOrgGap, 0};
        auto review = l.review;
        review.y = y;
        if (l.orgLinks > 1 + current.hasAbout && focused(current.hasAbout + 1))
          renderer.fillRect(review.x - 8, y - 2, 3, body + 5);
        orgCount(renderer, counts, StrId::STR_POA_OPEN_VOTES, open, org.governanceAt, org.openCount & 0x80);
        orgCount(renderer, review, StrId::STR_POA_REVIEW, reviewCount(org), org.reviewAt,
                 org.reviewCount & ReviewBounded, reviewCount(org) != 0);
        auto caption = coverage(org.governanceAt, baseline, latest);
        for (unsigned i = 0; !*caption && i < org.voteItems; ++i)
          if (voteWindowPassed(org.votes[i], now)) caption = tr(STR_POA_STALE);
        if (!*caption && open && (now < org.governanceAt || now - org.governanceAt > kDay))
          caption = tr(STR_POA_OPEN_AS_OF);
        if (!*caption && !org.voteItems) caption = tr(STR_POA_VOTE_EMPTY);
        drawLine(renderer, counts, kSmall, y + body + 2, caption);
        if (org.reviewAt) drawLine(renderer, review, kSmall, y + body + 2, coverage(org.reviewAt, baseline, latest));
      }
      if (end > unsigned(l.orgLinks))
        drawLine(renderer, l.body, kBody, sheet ? l.listTop - body - 4 : l.proposalsY, section, kBold);
    } else if (page == Page::Review) {
      char count[24];
      formatCount(count, sizeof(count), reviewCount(org), org.reviewAt, org.reviewCount & ReviewBounded);
      drawPair(renderer, l.body, kBody, l.body.y, orgName(org), count);
      const char* note = cacheWriteFailed                               ? tr(STR_POA_SAVE_FAILED)
                         : status[current.item.chain] == Status::Failed ? tr(STR_POA_FAILED_SAVED)
                         : !reviewLoaded && reviewNeedsRefresh()        ? tr(STR_POA_ITEMS_UNAVAILABLE)
                         : reviewLoaded < reviewCount(org) || (org.reviewCount & ReviewBounded)
                             ? tr(STR_POA_PARTIAL_DATA)
                             : coverage(org.reviewAt, coverageBaseline(current.item.chain), latest);
      drawLine(renderer, l.body, kSmall, l.body.y + body + 4, note);
    } else {
      const auto stamp = page == Page::Tasks ? &Org::tasksAt : page == Page::Ballots ? &Org::ballotsAt : nullptr;
      const auto limited = [&](Chain chain) {
        const auto& data = cached[chain];
        const auto indexed = coverageBaseline(chain);
        return *(stamp ? personalCoverage(data, indexed, latest, stamp) : coverage(data.membershipAt, indexed, latest));
      };
      const auto caption = limited(Arbitrum) || limited(Gnosis) ? tr(STR_POA_COVERAGE_LIMITED)
                           : page == Page::Tasks                ? tr(STR_POA_TASK_SCOPE)
                           : page == Page::Ballots              ? tr(STR_POA_BALLOTS_SCOPE)
                           : totals(cached).members.partial     ? tr(STR_POA_PARTIAL_SCOPE)
                                                                : tr(STR_POA_ORGS_SCOPE);
      drawLine(renderer, l.body, kSmall, l.body.y, caption);
    }
    for (unsigned i = std::max<unsigned>(start, l.orgLinks); i < end; ++i) {
      const auto rect = l.list(i - start, sheet);
      if (page == Page::Org) {
        const auto& vote = org.votes[i - l.orgLinks];
        const char* right = voteStatus(vote.stage);
        if (vote.stage == VoteStage::Open) {
          right = vote.ballot == Ballot::Cast     ? tr(STR_POA_CAST_SHORT)
                  : vote.ballot == Ballot::Uncast ? tr(STR_POA_UNCAST_SHORT)
                                                  : tr(STR_POA_MISSING);
        } else if (vote.stage == VoteStage::Scheduled && voteWindowPassed(vote, now)) {
          right = tr(STR_POA_SCHEDULED_AS_OF);
        }
        drawEntry(renderer, rect, focused(i), voteName(vote), modeName(vote.mode), right, l.wide ? 1 : 2);
      } else if (page == Page::Review) {
        if (i < reviewLoaded)
          drawEntry(renderer, rect, focused(i), reviewRows[i].title[0] ? reviewRows[i].title : tr(STR_POA_UNTITLED_TASK),
                    "", "", 2);
        else
          drawRow(renderer, rect, tr(STR_POA_REFRESH), "", focused(i));
      } else {
        const auto item = itemAt(page, i);
        const auto& result = cached[item.chain].orgs[item.org];
        if (page == Page::Organizations) {
          drawOrgRow(renderer, rect, orgName(result), chainName(item.chain), focused(i));
        } else {
          const char* itemTitle =
              page == Page::Tasks ? taskName(result.tasks[item.entry]) : ballotName(result.ballots[item.entry]);
          const char* detail =
              page == Page::Tasks ? taskStatus(result.tasks[item.entry]) : modeName(result.ballots[item.entry].mode);
          drawEntry(renderer, rect, focused(i), itemTitle, orgName(result), detail);
        }
      }
    }
    if (page != Page::Org && page != Page::Review && !selectable) {
      const auto profile = totals(cached);
      const auto available = page == Page::Tasks ? profile.tasks : profile.votes;
      drawLine(renderer, l.body, kBody, l.listTop + 9,
               !available.available || available.partial || available.value ? tr(STR_POA_ITEMS_UNAVAILABLE)
               : page == Page::Tasks                                        ? tr(STR_POA_NO_TASKS)
                                                                            : tr(STR_POA_NO_BALLOTS));
    }
  } else {
    const int textY = detailHeader(l, true, current.sheet == 0);
    drawDescription(l, textY);
  }

  const unsigned count = sheetCount(l);
  const bool idle = phase == Phase::Idle;
  if (!idle) {
    const auto message = phase == Phase::Cancelling ? tr(STR_POA_CANCELLING) : tr(STR_POA_REFRESHING);
    UITheme::drawCenteredText(renderer, l.footer, kSmall, l.footer.y + (l.footer.height - small) / 2, message);
  } else if (page == Page::Overview) {
    drawRow(renderer, l.footer, tr(STR_POA_REFRESH), overviewStatus, focused(selectable - 1), kSmall, true);
  } else if (count > 1) {
    char indicator[18];
    const unsigned sheet = page == Page::Protocol || readingDetail() ? current.sheet : l.sheet(current.focus);
    snprintf(indicator, sizeof(indicator), "%u / %u", sheet + 1, count);
    const int y = l.footer.y + (l.footer.height - small) / 2;
    UITheme::drawCenteredText(renderer, l.footer, kSmall, y, indicator);
    if (l.touch) {
      const int width = l.footer.width / 3;
      const Rect left{l.footer.x, l.footer.y, width, l.footer.height};
      const Rect right{l.footer.x + l.footer.width - width, l.footer.y, width, l.footer.height};
      for (const auto& cell : {left, right})
        renderer.drawRoundedRect(cell.x, cell.y, cell.width, cell.height, 1, 6, true);
      UITheme::drawCenteredText(renderer, left, kSmall, y, tr(STR_POA_PREVIOUS));
      UITheme::drawCenteredText(renderer, right, kSmall, y, tr(STR_POA_NEXT));
    }
  }

  if (!l.touch) {
    const auto select = idle && selectable ? tr(STR_OPEN) : "";
    const bool move = idle && (selectable > 1 || count > 1);
    const auto hints =
        mappedInput.mapLabels(tr(STR_BACK), select, move ? tr(STR_POA_PREVIOUS) : "", move ? tr(STR_POA_NEXT) : "");
    GUI.drawButtonHints(renderer, hints.btn1, hints.btn2, hints.btn3, hints.btn4);
  }
  renderer.displayBuffer(transitionRefresh.modeFor(0));
}
