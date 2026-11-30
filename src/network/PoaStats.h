#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

namespace poa_stats {

enum Chain : uint8_t { Arbitrum, Gnosis, ChainCount };
enum Measure : uint8_t { Known = 1, Bounded = 2, Dust = 4 };
enum class FundState : uint8_t { Unknown, Enabled, Paused };
enum class VoteMode : uint8_t { Unknown, Hybrid, Direct };
enum class VoteStage : uint8_t { Unknown, Open, Scheduled, Expired, Closed, Passed, Failed, Executed };
enum class Ballot : uint8_t { Unknown, Uncast, Cast };
enum class TaskState : uint8_t { Assigned, Submitted };
enum class Membership : uint8_t { Unknown, Complete, Bounded, NoIdentity };

#ifdef POA_COMPACT_LOGS
constexpr bool DetailedTrace = false;
#else
constexpr bool DetailedTrace = true;
#endif

constexpr uint8_t OrgLimit = 6;   // Per chain, including the Arbitrum pin.
constexpr uint8_t TaskLimit = 4;  // Per organization, plus one fetched for coverage.
constexpr uint8_t BallotLimit = 3;
constexpr uint8_t OpenLimit = 3;
constexpr uint8_t RecentLimit = 17;
constexpr uint16_t ReviewLimit = 33;
constexpr uint64_t NanoScale = 1000000000;
constexpr char PoaOrgId[] = "0xa71879ef0e38b15fe7080196c0102f859e0ca8e7b8c0703ec8df03c66befd069";

// The v1 SD payload used this size. Its review and former project/completion
// counts are discarded on migration because they have a different scope.
struct Snapshot {
  uint64_t organizations = 0;
  uint64_t accounts = 0;
  uint32_t indexedAt = 0;
  uint32_t block = 0;
  uint16_t recentWallets = 0;
  uint16_t legacySubmitted = 0;
  uint8_t recentFlags = 0;
  uint8_t registryFlags = 0;
  uint16_t reserved = 0;
};

struct Fund {
  uint64_t inNano = 0;
  uint64_t outNano = 0;
  uint32_t indexedAt = 0;
  uint8_t inFlags = 0;
  uint8_t outFlags = 0;
  FundState state = FundState::Unknown;
};

struct Operations {
  uint64_t sponsored = 0;
  uint64_t gasNano = 0;
  uint32_t indexedAt = 0;
  uint8_t flags = 0;
  uint8_t gasFlags = 0;
};

struct TaskCounts {
  uint32_t indexedAt = 0;
  uint32_t block = 0;
  uint16_t created = 0;
  uint16_t completed = 0;
  uint8_t flags = 0;
};

struct CashPaid {
  uint64_t nano = 0;
  uint32_t remainder = 0;  // Billionths of a nanodollar.
  uint32_t indexedAt = 0;
  uint32_t block = 0;
  uint8_t flags = 0;
};

struct Vote {
  char title[88]{};
  uint32_t startAt = 0;
  uint32_t endAt = 0;
  VoteMode mode = VoteMode::Unknown;
  VoteStage stage = VoteStage::Unknown;
  Ballot ballot = Ballot::Unknown;
};

struct Task {
  char title[88]{};
  uint32_t assignedAt = 0;
  uint32_t submittedAt = 0;
  TaskState state = TaskState::Assigned;
  bool projectDeleted = false;
};

struct PersonalBallot {
  char title[80]{};
  uint32_t votedAt = 0;
  VoteMode mode = VoteMode::Unknown;
};

struct Org {
  char id[67]{};
  char name[49]{};
  char manager[43]{};
  char role[45]{};  // One accepted role, with the full role count alongside it.
  uint8_t roles = 0;
  uint32_t detailBlock = 0;
  uint32_t governanceAt = 0;
  uint32_t reviewAt = 0;
  uint32_t tasksAt = 0;
  uint32_t historyAt = 0;
  uint32_t ballotsAt = 0;
  uint64_t votesCast = 0;
  uint64_t completed = 0;
  uint16_t reviewCount = 0;
  uint8_t openCount = 0;
  uint8_t voteItems = 0;  // Open votes, or one historical proposal.
  uint8_t taskCount = 0;
  uint8_t ballotItems = 0;
  std::array<Vote, OpenLimit> votes{};
  std::array<Task, TaskLimit> tasks{};
  std::array<PersonalBallot, BallotLimit> ballots{};
};

struct OrgFinance {
  enum Pot : uint8_t { Executor, BountyPool, Held, Claimed, Claimable };
  enum Section : uint8_t { Pots, Revenue, Shares, SectionCount };
  struct Stamp {
    uint32_t at = 0;
    uint32_t block = 0;
  };
  std::array<uint64_t, 5> nano{};
  std::array<Stamp, SectionCount> stamps{};
  uint32_t share = 0;  // Percent × 10000, floored. Zero supply leaves the ratio undefined.
  char member[24]{};
  char supply[24]{};
  bool aliased = false;
};

struct ChainData {
  Snapshot protocol{};
  Snapshot adoption{};
  Fund fund{};
  Operations operations{};
  uint32_t membershipBlock = 0;
  uint32_t membershipAt = 0;
  uint8_t orgCount = 0;  // Includes the pin even without an active role.
  Membership membership = Membership::Unknown;
  std::array<Org, OrgLimit> orgs{};
  uint32_t registryAt = 0;  // Registration and activity can advance independently.
  // Only the Arbitrum slot stores the union. Both activity blocks must match.
  std::array<uint32_t, ChainCount> walletBlocks{};
  uint8_t walletUnion = 0;
  std::array<uint8_t, 3> reserved{};
  TaskCounts taskCounts{};
  CashPaid bounties{};
  CashPaid claims{};
  CashPaid openBounties{};
  uint32_t openPeerBlock = 0;  // Other chain's block from the same cash projection pair.
  std::array<OrgFinance, OrgLimit> finance{};
};

constexpr unsigned DetailHeaderBytes = 16;
constexpr unsigned V6SummaryBytes = offsetof(ChainData, taskCounts);
constexpr unsigned V7SummaryBytes = offsetof(ChainData, openBounties);
constexpr unsigned V8SummaryBytes = offsetof(ChainData, finance);
constexpr unsigned DashboardVersion = 10;
constexpr unsigned summaryBytes(unsigned version) {
  switch (version) {
    case DashboardVersion:
    case 9:
      return sizeof(ChainData);
    case 8:
      return V8SummaryBytes;
    case 7:
      return V7SummaryBytes;
    default:
      return V6SummaryBytes;
  }
}
constexpr uint32_t cacheMarker(Chain chain, unsigned version) { return (0x504f4100 | (version << 1)) + chain; }
constexpr unsigned ReviewBounded = 0x8000;
constexpr unsigned ReviewCached = 0x4000;
constexpr unsigned ReviewFlags = ReviewBounded | ReviewCached;
constexpr unsigned ReviewItemLimit = 6;
constexpr unsigned reviewCount(const Org& org) { return org.reviewCount & ~ReviewFlags; }
constexpr unsigned reviewItems(const Org& org) {
  const auto count = reviewCount(org);
  return org.reviewCount & ReviewCached ? (count < ReviewItemLimit ? count : ReviewItemLimit) : 0;
}
constexpr uint8_t AboutEntry = 0;
constexpr uint8_t TaskEntry = 1;
constexpr uint8_t VoteEntry = TaskEntry + TaskLimit;
constexpr uint8_t BallotEntry = VoteEntry + OpenLimit;
constexpr uint8_t ReviewEntry = BallotEntry + BallotLimit;
constexpr uint8_t DetailEntries = ReviewEntry + ReviewItemLimit;
// Indexed control characters are sanitized, so this separator cannot collide with task content.
constexpr char SubmittedWorkMarker = '\x1e';
// Earlier v6 bounty strings were formatted without checking the network.
constexpr char ChainScopedBounty = '+';

struct Detail {
  uint8_t org = 0;
  uint8_t entry = 0;
  bool submission = false;
  bool clipped = false;
  bool hardDate = false;
  bool unknownBounty = false;
  uint32_t date = 0;
  uint32_t block = 0;
  char project[65]{};
  char symbol[20]{};
  char payout[80]{};
  char bounty[92]{};
  char text[4097]{};
};

using Dashboard = std::array<ChainData, ChainCount>;

bool isValid(const Snapshot& snapshot);
bool isPersonalOrgExcluded(Chain chain, std::string_view id);
void setPoaPin(ChainData& arbitrum);
const char* detailCache(Chain chain, int slot);
struct DetailIndex {
  std::array<std::array<uint32_t, DetailEntries>, OrgLimit> offsets{};
  bool loaded = false;
};
bool loadDetail(Chain chain, int slot, unsigned org, unsigned entry, uint32_t block, DetailIndex& index,
                Detail& detail);
uint8_t refresh(std::unique_ptr<Dashboard>& result, const Dashboard& previous,
                const std::array<int8_t, ChainCount>& slots, uint8_t& staged, const std::atomic<bool>& cancelled);

}  // namespace poa_stats
