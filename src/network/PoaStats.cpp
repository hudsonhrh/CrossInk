#include "PoaStats.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HalStorage.h>
#include <InflateReader.h>
#include <Logging.h>
#include <Memory.h>
#include <TrustedTime.h>
#include <Utf8.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <string_view>

#include "AppVersion.h"
#include "activities/reader/ProgressRecord.h"
#include "network/WifiUtils.h"
#include "network/html/PoaQuery.generated.h"

namespace poa_stats {
namespace {
constexpr char kTag[] = "POA";
constexpr const char* kEndpoints[] = {
    "https://api.studio.thegraph.com/query/73367/poa-arb-v-1/version/latest",
    "https://api.studio.thegraph.com/query/73367/poa-gnosis-v-1/version/latest",
};
constexpr const char* kRpcEndpoints[] = {"https://arb1.arbitrum.io/rpc", "https://rpc.gnosischain.com/"};
constexpr char kUsername[] = "hudsonhrh";
constexpr char kNoWallet[] = "0x0000000000000000000000000000000000000000";
constexpr const char* kHubs[] = {
    "0xd6659bcafadcb9cc2f57b7ae923c7f1ca4438a11",
    "0xdef1038c297493c0b5f82f0cdb49e929b53b4108",
};
constexpr char kFounder[] = "0xa6f4d9f44dd980b7168d829d5f74c2b00a46b2c9";
constexpr char kPoaTaskManager[] = "0x681f29751724d2bed331d3eb35e0c9b1c57af9f0";
constexpr const char* kHiddenGnosisOrgs[] = {
    "0x9c22ff5f21f0b81b113e63f7db6da94fedef11b2119b4088b89664fb9a3cb658",  // Test
    "0x4da432f1ecd4c0ac028ebde3a3f78510a21d54087b161590a63080d33b702b8d",  // Test2
    "0x204558076efb2042ebc9b034aab36d85d672d8ac1fa809288da5b453a4714aae",  // Test3
    "0x9e199fafc1079dfb2b375cdac741cefb6c51d5f471f8afffa517442b6160463c",  // Test5
    "0x263b2b29f392647f0fb8ddbb26f099e812ab4ba2777e5e07b906277164181f6b",  // Test6
    "0xf8eb3652e8f049128d4e3c9315875697f42990714f5e3410f15458805cc9073c",  // tkrjehbcuebc
};
// Every selection implicitly uses the same indexed block as _meta.
constexpr unsigned kMemberFetch = 33;
constexpr unsigned kPeopleFetch = 17;
constexpr unsigned kReviewFetch = 65;
constexpr unsigned kManagerFetch = 65;
constexpr unsigned kProjectFetch = 129;
constexpr unsigned kPendingFetch = 1000;
constexpr unsigned kTaskIdSlots = 2048;
constexpr unsigned kCashFetch = 129;
constexpr unsigned kOriginalFetch = 33;
constexpr unsigned kVoteFetch = OpenLimit + 1;
constexpr size_t kFundLimit = 17;
constexpr uint32_t kRecentWindow = 30 * 86400;
constexpr uint32_t kMinEpoch = 1577836800;
constexpr uint32_t kMaxEpoch = 4102444800;
constexpr size_t kMaxBody = 256 * 1024;
constexpr int kIoTimeoutMs = 5000;
constexpr uint32_t kRequestTimeoutMs = 12000;
constexpr int64_t kClockToleranceSeconds = 300;

struct Member {
  char id[67]{};
  char name[49]{};
  char role[45]{};
  uint8_t roles = 0;
};

using Address = std::array<uint8_t, 20>;
using WalletSample = std::array<Address, RecentLimit>;

// Four Gnosis holders produce a 5712-byte batch. Reuse this buffer size
// for the GraphQL request as well.
using Request = std::array<char, std::max<size_t>(PoaQueryOriginalSize + 760, 5713)>;

struct FinancePlan {
  char hash[67]{};
  std::array<Address, OrgLimit * 2> holders{};
  std::array<std::array<uint8_t, 2>, OrgLimit> pots{};
  uint8_t count = 0;

  uint8_t add(const Address& address) {
    const auto end = holders.begin() + count;
    const auto found = std::find(holders.begin(), end, address);
    if (found == end) holders[count++] = address;
    return found - holders.begin() + 1;
  }
};

constexpr const char* kSpool[] = {"/.crosspoint/poa_ar.tmp", "/.crosspoint/poa_gn.tmp"};
struct RequestDeadline {
  const std::atomic<bool>& cancelled;
  uint32_t started = millis();

  bool expired() const { return cancelled.load() || uint32_t(millis() - started) >= kRequestTimeoutMs; }

#ifndef SIMULATOR
  size_t headerBytes = 0;

  static esp_err_t onEvent(esp_http_client_event_t* event) {
    auto& request = *static_cast<RequestDeadline*>(event->user_data);
    if (event->event_id == HTTP_EVENT_ON_HEADER) {
      request.headerBytes += strlen(event->header_key) + strlen(event->header_value) + 4;
    }
    // IDF can perform several socket reads inside fetch_headers() or read().
    // Interrupt a response that keeps making progress past the deadline or
    // header budget. Only the worker shuts down and cleans up its socket.
    if ((event->event_id == HTTP_EVENT_ON_HEADER || event->event_id == HTTP_EVENT_ON_DATA) &&
        (request.expired() || request.headerBytes > 8192)) {
      const int socket = esp_http_client_get_socket(event->client);
      if (socket >= 0) shutdown(socket, SHUT_RDWR);
    }
    return ESP_OK;
  }
#endif
};

// ArduinoJson owns these allocations. Bound the pool even if a response packs
// thousands of tiny values into the body. The prefix accounts for realloc/free.
class JsonBudget final : public ArduinoJson::Allocator {
  static constexpr size_t kBudget = (sizeof(void*) == 4 ? 14 : 28) * 1024;
  static constexpr size_t kPrefix = alignof(std::max_align_t);
  size_t used = 0;

 public:
  void* allocate(size_t size) override { return reallocate(nullptr, size); }

  void deallocate(void* ptr) override {
    if (!ptr) return;
    auto* base = static_cast<char*>(ptr) - kPrefix;
    used -= *reinterpret_cast<size_t*>(base);
    std::free(base);
  }

  void* reallocate(void* ptr, size_t size) override {
    if (!size) {
      deallocate(ptr);
      return nullptr;
    }
    auto* base = ptr ? static_cast<char*>(ptr) - kPrefix : nullptr;
    const size_t old = base ? *reinterpret_cast<size_t*>(base) : 0;
    const size_t other = used - old;
    if (size > kBudget - other || kPrefix > kBudget - other - size) return nullptr;
    const size_t bytes = kPrefix + size;
    auto* resized = static_cast<char*>(std::realloc(base, bytes));
    if (!resized) return nullptr;
    *reinterpret_cast<size_t*>(resized) = bytes;
    used = other + bytes;
    return resized + kPrefix;
  }
};

struct Span {
  uint32_t start = 0;
  uint32_t end = 0;
  explicit operator bool() const { return end > start; }
};

struct OriginalRow {
  Span span;
  uint32_t taskKey = 0;
};
using OriginalRows = std::array<OriginalRow, kOriginalFetch>;

struct ParseWorkspace {
  // Reuse one detail body across rows and chains and keep it off the worker stack.
  Detail detail;
  OriginalRows originals{};
  std::array<Member, OrgLimit> members{};
  uint8_t memberCount = 0;
  bool memberBounded = false;
  std::array<WalletSample, ChainCount> wallets{};
};

constexpr int hexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  c |= 0x20;
  return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// Index the envelope on SD and materialize one section or row after TLS closes.
class JsonInput {
  HalFile& file;
  char buffer[512];
  uint32_t offset = 0;
  uint32_t base = 0;
  const uint32_t size;
  uint32_t limit;
  unsigned bytes = 0;
  bool failed = false;

 public:
  explicit JsonInput(HalFile& file) : file(file), size(file.fileSize()), limit(size) {}
  uint32_t position() const { return offset; }
  bool ioFailed() const { return failed; }
  void seek(uint32_t pos, uint32_t end) {
    offset = pos;
    limit = end;
  }

  int peek() {
    if (offset >= limit) return -1;
    if (offset < base || offset >= base + bytes) {
      base = offset;
      const int count = file.seek(offset) ? file.read(buffer, sizeof(buffer)) : -1;
      bytes = count > 0 ? count : 0;
      if (!bytes) {
        failed = true;
        return -1;
      }
    }
    return static_cast<unsigned char>(buffer[offset - base]);
  }
  int read() {
    const int c = peek();
    if (c >= 0) ++offset;
    return c;
  }
  int space() {
    int c;
    while ((c = peek()) == ' ' || c == '\n' || c == '\r' || c == '\t') read();
    return c;
  }
  bool take(int c) { return space() == c && read() == c; }

  bool string() {
    int c;
    while ((c = read()) >= ' ') {
      if (c == '"') return true;
      if (c == '\\' && read() < ' ') return false;
    }
    return false;
  }

  Span value() {
    const int first = space();
    const uint32_t start = offset;
    if (first == '{' || first == '[') {
      int depth = 0;
      for (int c; (c = read()) >= 0;) {
        if (c == '"' && !string()) return {};
        if ((c == '{' || c == '[') && ++depth > 16) return {};
        if (c == '}' || c == ']') {
          if (--depth == 0) return {start, offset};
        }
      }
      return {};
    }
    if (first == '"') {
      read();
      return string() ? Span{start, offset} : Span{};
    }
    for (int c; (c = peek()) > ' ' && c != ',' && c != '}' && c != ']';) read();
    return {start, offset};
  }

  template <typename Visit>
  bool fields(Span object, Visit visit) {
    return fields(object, &visit, [](void* ctx, std::string_view name, Span field) {
      return (*static_cast<Visit*>(ctx))(name, field);
    });
  }

  [[gnu::noinline]] bool fields(Span object, void* ctx, bool (*visit)(void*, std::string_view, Span)) {
    seek(object.start, object.end);
    if (!take('{')) return false;
    if (take('}')) return true;
    do {
      char name[32];
      if (!take('"')) return false;
      size_t n = 0;
      int c;
      while ((c = read()) != '"') {
        if (c < ' ' || c == '\\' || n == sizeof(name) - 1) return false;
        name[n++] = c;
      }
      name[n] = 0;
      if (!take(':')) return false;
      const Span field = value();
      if (!field || !visit(ctx, name, field)) return false;
      seek(field.end, object.end);
    } while (take(','));
    return take('}') && space() < 0;
  }

  bool load(Span span, JsonDocument& doc, bool deferDescriptions = false);

  bool readDescription(uint32_t position, Detail& detail, size_t offset) {
    seek(position, size);
    if (read() != '"') return false;
    auto* out = detail.text + offset;
    const auto end = detail.text + sizeof(detail.text) - 1;
    for (int byte; (byte = read()) >= ' ';) {
      if (byte == '"') {
        *out = 0;
        return true;
      }
      char encoded[4];
      size_t length = 1;
      encoded[0] = byte;
      if (byte == '\\') {
        byte = read();
        if (byte == 'u') {
          auto cp = codeUnit();
          if (cp >= 0xd800 && cp <= 0xdbff) {
            if (read() != '\\' || read() != 'u') return false;
            const auto low = codeUnit();
            if (low < 0xdc00 || low > 0xdfff) return false;
            cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
          }
          if (cp > 0x10ffff || (cp >= 0xdc00 && cp <= 0xdfff)) return false;
          length = utf8AppendCodepoint(encoded, cp) - encoded;
        } else {
          constexpr std::string_view escaped = "\\\"/bfnrt";
          const auto i = escaped.find(static_cast<char>(byte));
          if (i == std::string_view::npos) return false;
          encoded[0] = "\\\"/\b\f\n\r\t"[i];
        }
      }
      if (length > size_t(end - out)) {
        detail.text[utf8SafeTruncateBuffer(detail.text, out - detail.text)] = 0;
        detail.clipped = true;
        return true;
      }
      if ((static_cast<unsigned char>(encoded[0]) < ' ' && encoded[0] != '\n') || encoded[0] == 127) encoded[0] = ' ';
      memcpy(out, encoded, length);
      out += length;
    }
    return false;
  }

 private:
  uint32_t codeUnit() {
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) {
      const auto digit = hexDigit(read());
      if (digit < 0) return UINT32_MAX;
      value = (value << 4) + digit;
    }
    return value;
  }
};

// Large rows can contain several full descriptions. Feed ArduinoJson small
// file offsets for those strings and decode only descriptions we keep.
class DescriptionRefs {
  JsonInput& input;
  const bool enabled;
  char pending[12]{};
  const char* next = pending;
  int candidate = -1;
  bool quoted = false;
  bool escaped = false;
  enum { None, Colon, Value } field = None;

 public:
  DescriptionRefs(JsonInput& input, bool enabled) : input(input), enabled(enabled) {}
  int read() {
    if (!enabled) return input.read();
    if (*next) return *next++;
    const int byte = input.read();
    constexpr std::string_view key = "description";
    if (quoted) {
      if (!escaped && byte == '"') {
        quoted = false;
        field = candidate == int(key.size()) ? Colon : None;
      } else {
        candidate = candidate >= 0 && size_t(candidate) < key.size() && byte == key[candidate] ? candidate + 1 : -1;
        escaped = !escaped && byte == '\\';
      }
      return byte;
    }
    if (byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n') return byte;
    if (field == Colon && byte == ':') {
      field = Value;
      return byte;
    }
    const bool description = field == Value;
    field = None;
    if (byte == '"') {
      if (description && input.peek() != '"') {
        const auto position = input.position() - 1;
        if (!input.string()) return -1;
        // Negative offsets keep null and the empty string distinct.
        snprintf(pending, sizeof(pending), "-%lu", static_cast<unsigned long>(position));
        next = pending + 1;
        return pending[0];
      }
      candidate = 0;
      quoted = true;
      escaped = false;
    }
    return byte;
  }
  size_t readBytes(char* out, size_t size) {
    size_t n = 0;
    while (n < size) {
      const int byte = read();
      if (byte < 0) break;
      out[n++] = byte;
    }
    return n;
  }
};

bool JsonInput::load(Span span, JsonDocument& doc, bool deferDescriptions) {
  doc.clear();
  if (!span) return false;
  seek(span.start, span.end);
  const DeserializationOption::NestingLimit depth(14);
  // One reader type keeps ArduinoJson's decoder from being instantiated twice.
  DescriptionRefs refs(*this, deferDescriptions);
  return !deserializeJson(doc, refs, depth) && !failed;
}

constexpr const char* kSections[] = {"_meta",
                                     "orgRegistryContracts",
                                     "universalAccountRegistries",
                                     "paymasterHubContracts",
                                     "users",
                                     "roles",
                                     "hats",
                                     "review",
                                     "people",
                                     "pinUser",
                                     "pin",
                                     "originals",
                                     "managers",
                                     "bounties",
                                     "claims",
                                     "openBounties"};
enum Section {
  Meta,
  Registry,
  Accounts,
  Hub,
  Activity,
  Roles,
  Hats,
  Review,
  People,
  PinUser,
  Pin,
  Originals,
  Managers,
  Bounties,
  Claims,
  OpenBounties
};

[[gnu::noinline]] bool isDigits(std::string_view value) {
  for (const char c : value)
    if (c < '0' || c > '9') return false;
  return !value.empty();
}

[[gnu::noinline]] bool appendDecimal(uint64_t& number, unsigned digit) {
  if (digit > 9 || number > UINT64_MAX / 10 || (number == UINT64_MAX / 10 && digit > UINT64_MAX % 10)) return false;
  number = number * 10 + digit;
  return true;
}

bool readCounter(const JsonVariantConst field, uint64_t& count) {
  const auto text = field.as<JsonString>();
  if (text.size() == 0) return false;
  count = 0;
  for (const char c : std::string_view(text.c_str(), text.size()))
    if (!appendDecimal(count, c - '0')) return false;
  return true;
}

std::string_view view(JsonVariantConst field) {
  const auto value = field.as<JsonString>();
  return value.isNull() ? std::string_view{} : std::string_view(value.c_str(), value.size());
}

// Share field lookup and conversion across indexed keys.
[[gnu::noinline]] JsonVariantConst jsonField(JsonVariantConst object, const char* key) { return object[key]; }

[[gnu::noinline]] std::string_view fieldText(JsonVariantConst object, const char* key) {
  return view(jsonField(object, key));
}

[[gnu::noinline]] bool scopedUser(JsonObjectConst user, std::string_view org) {
  const auto id = fieldText(user, "id");
  return id.size() == org.size() + sizeof(kFounder) && id.substr(0, org.size()) == org && id[org.size()] == '-' &&
         id.substr(org.size() + 1) == kFounder && fieldText(user, "address") == kFounder;
}

[[gnu::noinline]] bool isHexId(std::string_view id, size_t bytes) {
  if (id.size() != 2 + 2 * bytes || id[0] != '0' || id[1] != 'x') return false;
  id.remove_prefix(2);
  for (const char c : id)
    if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) return false;
  return true;
}

bool readTime(JsonVariantConst field, uint32_t max, uint32_t& date) {
  uint64_t epoch;
  if (!readCounter(field, epoch) || epoch < kMinEpoch || epoch > max) return false;
  date = static_cast<uint32_t>(epoch);
  return true;
}

// Keep the remainder while summing, so two sub-nanounit inputs may carry
// into the displayed precision. Reject values beyond the cache's range.
struct NativeSum {
  uint64_t nano = 0;
  uint32_t remainder = 0;

  bool add(std::string_view amount, unsigned decimals = 18) {
    if (amount.empty() || amount.size() > 29 || (amount.size() > 1 && amount[0] == '0')) return false;
    const size_t split = decimals == 6 ? amount.size() : (amount.size() > 9 ? amount.size() - 9 : 0);
    uint64_t whole = 0;
    uint32_t part = 0;
    constexpr uint64_t max = std::numeric_limits<uint64_t>::max();
    for (size_t i = 0; i < amount.size(); ++i) {
      if (amount[i] < '0' || amount[i] > '9') return false;
      const unsigned digit = amount[i] - '0';
      if (i >= split) {
        part = part * 10 + digit;
      } else if (!appendDecimal(whole, digit)) {
        return false;
      }
    }
    if (decimals == 6) {
      if (whole > max / 1000) return false;
      whole *= 1000;
    }
    return combine({whole, part});
  }

  uint8_t flags(bool bounded) const { return Known | (bounded ? Bounded : 0) | (!nano && remainder ? Dust : 0); }

  bool combine(const NativeSum& value) {
    const uint32_t tail = remainder + value.remainder;
    const bool carry = tail >= NanoScale;
    if (value.nano > UINT64_MAX - nano || (carry && value.nano == UINT64_MAX - nano)) return false;
    nano += value.nano + carry;
    remainder = tail % NanoScale;
    return true;
  }

  uint64_t displayNano() const { return nano ? nano : remainder != 0; }
};

bool addRows(JsonArrayConst rows, const char* idKey, size_t idBytes, const char* amountKey, NativeSum& total) {
  if (rows.isNull() || rows.size() > kFundLimit) return false;
  std::string_view previous, previousAmount;
  for (const JsonObjectConst row : rows) {
    const auto id = view(row[idKey]);
    const auto amount = view(row[amountKey]);
    if (!isHexId(id, idBytes) || id < previous) return false;
    if (id == previous) {
      if (amount != previousAmount) return false;
      continue;
    }
    if (!total.add(amount)) return false;
    previous = id;
    previousAmount = amount;
  }
  return true;
}

bool readFund(Chain chain, JsonArrayConst hubs, uint32_t at, Fund& fund) {
  if (hubs.size() != 1) return false;
  const JsonObjectConst hub = hubs[0];
  const auto paused = jsonField(hub, "solidarityDistributionPaused");
  if (fieldText(hub, "id") != kHubs[chain] || !paused.is<bool>()) return false;

  // These native-asset counters belong to the pinned hubs. The hub balance is
  // seeded then incremented, so it cannot tell us what left the fund.
  const JsonArrayConst donations = jsonField(hub, "donations");
  const JsonArrayConst orgs = jsonField(hub, "orgConfigs");
  NativeSum inflow, outflow;
  if (!inflow.add(fieldText(hub, "totalFeesCollected")) || !addRows(donations, "id", 36, "amount", inflow) ||
      !addRows(orgs, "orgId", 32, "totalSolidarityReceived", outflow)) {
    return false;
  }
  fund.indexedAt = at;
  fund.inNano = inflow.nano;
  fund.inFlags = inflow.flags(donations.size() == kFundLimit);
  fund.outNano = outflow.nano;
  fund.outFlags = outflow.flags(orgs.size() == kFundLimit);
  fund.state = paused.as<bool>() ? FundState::Paused : FundState::Enabled;
  return true;
}

constexpr bool readAddress(std::string_view text, Address& address) {
  if (text.size() != 42 || text[0] != '0' || (text[1] != 'x' && text[1] != 'X')) return false;
  for (size_t i = 0; i < address.size(); ++i) {
    const int high = hexDigit(text[2 + 2 * i]), low = hexDigit(text[3 + 2 * i]);
    if (high < 0 || low < 0) return false;
    address[i] = (high << 4) | low;
  }
  return true;
}

struct PayoutToken {
  Address address;
  const char* symbol;
  Chain chain;
  uint8_t decimals;
  bool cash = true;
};

constexpr auto address(std::string_view hex) {
  Address bytes{};
  readAddress(hex, bytes);
  return bytes;
}
constexpr PayoutToken kTokens[] = {
    {address("0xaf88d065e77c8cc2239327c5edb3a432268e5831"), "USDC", Arbitrum, 6},
    {address("0xff970a61a04b1ca14834a43f5de4533ebddb5cc8"), "USDC.e", Arbitrum, 6},
    {address("0xddafbb505ad214d7b80b1f830fccc89b60fb7a83"), "USDC", Gnosis, 6},
    {address("0x2a22f9c3b484c3629090feed35f17ff8f88f76f0"), "USDC.e", Gnosis, 6},
    {address("0xa555d5344f6fb6c65da19e403cb4c1ec4a1a5ee3"), "BREAD", Gnosis, 18},
    {address("0xe91d153e0b41518a2ce8dd3d7944fa863463a97d"), "WXDAI", Gnosis, 18},
    {address("0xaf204776c7245bf4147c2612bf6e5972ee483701"), "sDAI", Gnosis, 18, false},
};

const PayoutToken* payoutToken(Chain chain, const Address& token) {
  for (const auto& known : kTokens) {
    if (chain == known.chain && token == known.address) return &known;
  }
  return nullptr;
}

bool readActivity(JsonArrayConst rows, Snapshot& sample, WalletSample& wallets) {
  if (rows.isNull() || rows.size() > RecentLimit) return false;
  const uint32_t cutoff = sample.indexedAt - kRecentWindow;
  uint32_t previous = sample.indexedAt;
  unsigned count = 0;
  for (const JsonObjectConst row : rows) {
    Address address;
    uint32_t at;
    if (!readAddress(fieldText(row, "address"), address) || !readTime(jsonField(row, "lastActiveAt"), previous, at))
      return false;
    previous = at;
    const auto end = wallets.begin() + count;
    if (at >= cutoff && std::find(wallets.begin(), end, address) == end) wallets[count++] = address;
  }
  sample.recentWallets = count;
  sample.recentFlags = Known | (rows.size() == RecentLimit && previous >= cutoff ? Bounded : 0);
  return true;
}

[[gnu::noinline]] size_t post(const char* url, Chain chain, char* buffer, int requestSize, HalFile& file,
                              const std::atomic<bool>& cancelled, size_t maxBody = kMaxBody) {
  RequestDeadline deadline{cancelled};
  esp_http_client_config_t config = {};
  config.url = url;
  config.method = HTTP_METHOD_POST;
  config.crt_bundle_attach = esp_crt_bundle_attach;
  config.timeout_ms = kIoTimeoutMs;
  config.buffer_size = 1024;
  config.buffer_size_tx = 1024;
#ifndef SIMULATOR
  config.disable_auto_redirect = true;
  config.event_handler = RequestDeadline::onEvent;
  config.user_data = &deadline;
#endif

  const auto client = esp_http_client_init(&config);
  if (!client) {
    LOG_ERR(kTag, "Cannot allocate HTTPS client for chain %u", static_cast<unsigned>(chain));
    return 0;
  }

  size_t size = 0;
  int status = 0;

  if (esp_http_client_set_header(client, "Content-Type", "application/json") == ESP_OK &&
      esp_http_client_set_header(client, "User-Agent", AppVersion::userAgent()) == ESP_OK &&
      esp_http_client_set_header(client, "Connection", "close") == ESP_OK) {
#ifdef SIMULATOR
    // The simulator's ESP adapter supplies POST data through set_post_field.
    const bool sent = esp_http_client_set_post_field(client, buffer, requestSize) == ESP_OK &&
                      esp_http_client_open(client, requestSize) == ESP_OK;
#else
    const bool sent = esp_http_client_open(client, requestSize) == ESP_OK && !deadline.expired() &&
                      esp_http_client_write(client, buffer, requestSize) == requestSize;
#endif
    if (sent && !deadline.expired()) {
      const auto length = esp_http_client_fetch_headers(client);
      status = esp_http_client_get_status_code(client);
      if (status == 200 && length >= 0 && length <= static_cast<int64_t>(maxBody)) {
        // fetch_headers may have already parsed body bytes into its receive
        // buffer. Drain that buffer even if IDF reports a complete response.
        const size_t capacity = length > 0 ? static_cast<size_t>(length) : maxBody;
        // The request is no longer needed after its bytes have been sent.
        while (!deadline.expired() && (length == 0 || size < capacity)) {
          const size_t room = std::min<size_t>(512, capacity - size);
          const int read = esp_http_client_read(client, buffer, room ? room : 1);
          if (read < 0 || (read > 0 && (!room || file.write(buffer, read) != size_t(read)))) {
            size = 0;
            break;
          }
          if (read == 0) break;
          size += read;
        }
        if (deadline.expired() || (length > 0 && size != capacity) ||
            !esp_http_client_is_complete_data_received(client)) {
          size = 0;
        }
#ifndef SIMULATOR
        if (deadline.headerBytes > 8192) size = 0;
#endif
      }
    }
  }

  if (!size && !cancelled.load()) {
    int tlsError = 0;
    int tlsFlags = 0;
    esp_http_client_get_and_clear_last_tls_error(client, &tlsError, &tlsFlags);
    LOG_ERR(kTag, "HTTPS POST chain %u failed (HTTP %d, TLS %d, flags %x)", static_cast<unsigned>(chain), status,
            tlsError, static_cast<unsigned>(tlsFlags));
  }
  esp_http_client_cleanup(client);
  if (DetailedTrace && size)
    LOG_INF(kTag, "HTTPS chain %u: POST %d bytes, response %u bytes in %lu ms", unsigned(chain), requestSize,
            unsigned(size), static_cast<unsigned long>(millis() - deadline.started));
  return size;
}

std::string_view view(const char* text) { return text; }

[[gnu::noinline]] void copyText(char* dest, size_t capacity, std::string_view value) {
  const bool clipped = value.size() >= capacity;
  const size_t size = clipped ? utf8SafeTruncateBuffer(value.data(), capacity - 4) : value.size();
  for (size_t i = 0; i < size; ++i) {
    const auto c = static_cast<unsigned char>(value[i]);
    dest[i] = c < ' ' || c == 127 ? ' ' : value[i];
  }
  if (clipped) memcpy(dest + size, "…", 3);
  dest[size + (clipped ? 3 : 0)] = '\0';
}

template <size_t N>
[[gnu::always_inline]] inline void copyText(char (&dest)[N], std::string_view value) {
  copyText(dest, N, value);
}

// Remove just the failed field, or the nullable field where GraphQL bubbled
// up a null. This keeps a missing module distinct from a failed module query.
bool invalidateErrorPath(JsonVariant data, JsonArrayConst path, size_t start) {
  for (size_t i = start; i < path.size(); ++i) {
    if (const auto key = path[i].as<const char*>(); key && *key && data.is<JsonObject>()) {
      auto object = data.as<JsonObject>();
      auto field = object[key];
      if (field.isNull() || i + 1 == path.size()) {
        object.remove(key);
        return true;
      }
      data = field.as<JsonVariant>();
    } else if (path[i].is<size_t>() && data.is<JsonArray>()) {
      auto field = data.as<JsonArray>()[path[i].as<size_t>()];
      if (field.isNull() || i + 1 == path.size()) {
        field.set(nullptr);
        return true;
      }
      data = field.as<JsonVariant>();
    } else {
      return false;
    }
  }
  return false;
}

struct Envelope {
  std::array<Span, std::size(kSections)> sections{};
  Span errors;
};

class Reply {
  JsonInput input;
  JsonBudget budget;
  JsonDocument errors{&budget};
  const Envelope& envelope;
  OriginalRows* originals = nullptr;

  bool apply(JsonDocument& doc, Section section, int row) {
    for (JsonObjectConst error : errors.as<JsonArrayConst>()) {
      const JsonArrayConst path = jsonField(error, "path");
      if (view(path[0]) != kSections[section]) continue;
      size_t depth = 1;
      if (row >= 0 && path.size() > 1) {
        if (!path[1].is<int>()) return false;
        if (path[1].as<int>() != row) continue;
        ++depth;
      }
      if (depth == path.size() || !invalidateErrorPath(doc.as<JsonVariant>(), path, depth)) return false;
    }
    return true;
  }

 public:
  JsonDocument doc{&budget};
  Reply(HalFile& file, const Envelope& envelope) : input(file), envelope(envelope) {}

  bool index(uint32_t size, Envelope& out) {
    Span data;
    if (!input.fields({0, size}, [&](std::string_view name, Span field) {
          if (name == "data") data = field;
          if (name == "errors") out.errors = field;
          return true;
        }))
      return false;
    return input.fields(data, [&](std::string_view name, Span field) {
      for (size_t i = 0; i < out.sections.size(); ++i) {
        if (name != kSections[i]) continue;
        if (out.sections[i]) return false;
        out.sections[i] = field;
        break;
      }
      return true;
    });
  }

  bool ioFailed() const { return input.ioFailed(); }

  bool open() {
    if (!envelope.errors) return true;
    if (!input.load(envelope.errors, errors) || !errors.is<JsonArray>()) return false;
    for (const auto error : errors.as<JsonArrayConst>()) {
      const JsonArrayConst path = jsonField(error, "path");
      if (!path.size() || !path[0].is<JsonString>()) return false;
    }
    return true;
  }

  bool clean(Section section) const {
    for (JsonObjectConst error : errors.as<JsonArrayConst>()) {
      if (view(jsonField(error, "path")[0]) == kSections[section]) return false;
    }
    return true;
  }

  JsonVariantConst get(Section section) {
    return load(envelope.sections[section], doc, section) && apply(doc, section, -1) ? doc.as<JsonVariantConst>()
                                                                                     : JsonVariantConst{};
  }

  bool readDescription(JsonVariantConst source, Detail& detail, size_t offset = 0) {
    const auto ref = source.as<int32_t>();
    if (ref >= 0 || ref < -static_cast<int32_t>(kMaxBody)) return false;
    if (!input.readDescription(-ref, detail, offset)) {
      detail.text[offset] = 0;
      LOG_ERR(kTag, "Invalid indexed description");
    }
    return true;
  }

  void indexOriginals(OriginalRows& index) {
    originals = &index;
    index = {};
    bool bounded = false;
    rows(Originals, kOriginalFetch, bounded, [](JsonObjectConst) { return true; });
  }

  template <typename Visit>
  void findOriginal(std::string_view taskId, Visit visit) {
    if (!originals) return;
    const auto key = progress_record::crc32(reinterpret_cast<const uint8_t*>(taskId.data()), taskId.size());
    JsonDocument candidate(&budget);  // Keep the calling Person row live until its task ends.
    for (unsigned i = 0; i < originals->size(); ++i) {
      const auto& row = (*originals)[i];
      if (row.span && row.taskKey == key && load(row.span, candidate, Originals) && apply(candidate, Originals, i) &&
          visit(candidate.as<JsonObjectConst>()))
        return;
    }
  }

  template <typename Visit>
  bool rows(Section section, unsigned cap, bool& bounded, Visit visit) {
    return scanRows(section, cap, bounded, [&](unsigned row, Span item) {
      const auto object = loadRow(section, row, item);
      return object && visit(object);
    });
  }

  bool cashRows(Section section, Chain chain, const Snapshot& sample, CashPaid& target,
                const std::atomic<bool>& cancelled);

 private:
  [[gnu::noinline]] JsonObjectConst loadRow(Section section, unsigned row, Span item) {
    if (!load(item, doc, section) || !apply(doc, section, row)) return {};
    const auto object = doc.as<JsonObjectConst>();
    if (section == Originals && object) {
      const auto id = fieldText(object, "id");
      if (id.size() > 47 && id[id.size() - 47] == '-') {
        // Use the hash only to skip unrelated rows. The full ID and CID
        // are checked when a task consumes the record.
        (*originals)[row] = {item, progress_record::crc32(reinterpret_cast<const uint8_t*>(id.data()), id.size() - 47)};
      }
    }
    return object;
  }

  bool load(Span span, JsonDocument& json, Section section) {
    const bool large = span.end - span.start > 8192;
    return input.load(span, json,
                      section == Originals || section == Review || (large && (section == People || section == Pin || section == PinUser)));
  }

  template <typename Visit>
  bool scanRows(Section section, unsigned cap, bool& bounded, Visit visit) {
    return scanRows(section, cap, bounded, &visit,
                    [](void* ctx, unsigned row, Span item) { return (*static_cast<Visit*>(ctx))(row, item); });
  }

  bool scanRows(Section section, unsigned cap, bool& bounded, void* ctx, bool (*visit)(void*, unsigned, Span)) {
    const auto span = envelope.sections[section];
    input.seek(span.start, span.end);
    if (!input.take('[')) return false;
    unsigned row = 0;
    if (input.take(']')) return clean(section) && input.space() < 0;
    do {
      const Span item = input.value();
      if (!item || row == cap) return false;
      const bool accepted = visit(ctx, row, item);
      if (!accepted && section != People) return false;
      bounded |= !accepted;
      ++row;
      input.seek(item.end, span.end);
    } while (input.take(','));
    bounded |= row == cap;
    return input.take(']') && input.space() < 0;
  }
};

bool validWorkId(std::string_view id) {
  if (id.size() < 44 || id[42] != '-' || !isHexId(id.substr(0, 42), 20)) return false;
  const auto number = id.substr(43);
  return (number.size() == 1 || number.front() != '0') && isDigits(number);
}

bool Reply::cashRows(Section section, Chain chain, const Snapshot& sample, CashPaid& target,
                     const std::atomic<bool>& cancelled) {
  if (!clean(section)) return false;
  const bool claims = section == Claims;
  const char* status = section == OpenBounties ? "Open" : "Completed";
  const char* tokenKey = claims ? "payoutToken" : "bountyToken";
  const char* amountKey = claims ? "totalClaimed" : "bountyPayout";
  NativeSum money{};
  char previous[122]{};  // Address, hyphen, uint256 decimal ID and NUL.
  bool bounded = false;
  const bool valid = rows(section, kCashFetch, bounded, [&](JsonObjectConst row) {
    const auto id = fieldText(row, "id");
    const auto amount = view(row[amountKey]);
    Address token;
    if (cancelled.load() || id.size() >= sizeof(previous) || !validWorkId(id) || id <= view(previous) ||
        (!claims && fieldText(row, "status") != status) || !readAddress(view(row[tokenKey]), token) || amount.empty() ||
        amount.size() > 78 || amount.front() == '0' || !isDigits(amount))
      return false;
    if (section == OpenBounties) {
      const auto deleted = jsonField(row, "project")["deleted"];
      if (!deleted.is<bool>() || deleted.as<bool>()) return false;
    }
    memcpy(previous, id.data(), id.size());
    previous[id.size()] = 0;
    // TaskManager supports ERC-20 bounties only. PaymentManager uses zero
    // for actual native transfers, which are USD-equivalent only on Gnosis.
    if (token == Address{}) return !claims || chain != Gnosis || money.add(amount);
    const auto* known = payoutToken(chain, token);
    return !known || !known->cash || money.add(amount, known->decimals);
  });
  if (!valid) return false;
  target = {money.nano, money.remainder, sample.indexedAt, sample.block, uint8_t(Known | (bounded ? Bounded : 0))};
  return true;
}

// Return ID + 1, reserving zero for empty projects and hash slots.
unsigned taskOrdinal(JsonVariantConst row) {
  uint64_t n;
  return readCounter(jsonField(row, "n"), n) && n < UINT16_MAX ? unsigned(n) + 1 : 0;
}

bool insertTaskId(uint8_t* slots, unsigned ordinal) {
  unsigned index = uint16_t(ordinal * 40503u) >> 5;
  for (;;) {
    auto* slot = slots + 2 * index;
    const unsigned seen = progress_record::readU16(slot);
    if (seen == ordinal) return false;
    if (!seen) {
      progress_record::writeU16(slot, ordinal);
      return true;
    }
    index = (index + 1) % kTaskIdSlots;
  }
}

bool readTaskCounts(Reply& reply, const Snapshot& sample, TaskCounts& counts, Detail& scratch,
                    const std::atomic<bool>& cancelled) {
  if (!reply.clean(Managers)) return false;
  unsigned created = 0, pending = 0;
  char previous[43]{};
  bool bounded = false;
  // Details are built later. Reuse their text buffer for unique IDs within one manager.
  static_assert(sizeof(scratch.text) >= 2 * kTaskIdSlots && kTaskIdSlots > kPendingFetch + kProjectFetch);
  auto* ids = reinterpret_cast<uint8_t*>(scratch.text);
  const bool complete = reply.rows(Managers, kManagerFetch, bounded, [&](JsonObjectConst manager) {
    const auto id = fieldText(manager, "id");
    const JsonArrayConst projects = jsonField(manager, "projects");
    if (cancelled.load() || !isHexId(id, 20) || id <= std::string_view(previous) || projects.isNull() ||
        projects.size() >= kProjectFetch)
      return false;
    memcpy(previous, id.data(), id.size());
    memset(ids, 0, 2 * kTaskIdSlots);
    unsigned highest = 0;
    for (const JsonObjectConst project : projects) {
      const JsonArrayConst last = project["last"], todo = project["todo"];
      if (last.isNull() || last.size() > 1 || todo.isNull() || todo.size() >= kPendingFetch - pending) return false;
      const unsigned end = last.size() ? taskOrdinal(last[0]) : 0;
      if (last.size() && (!end || !insertTaskId(ids, end))) return false;
      highest = std::max(highest, end);
      unsigned previousTask = 0;
      for (const JsonVariantConst row : todo) {
        const unsigned current = taskOrdinal(row);
        if (current <= previousTask || current > end || (current != end && !insertTaskId(ids, current))) return false;
        previousTask = current;
        ++pending;
      }
    }
    // Created IDs are gapless from zero within each manager, across all projects.
    created += highest;
    return created <= UINT16_MAX;
  });
  if (!complete || bounded || pending > created) return false;
  counts = {sample.indexedAt, sample.block, uint16_t(created), uint16_t(created - pending), Known};
  return true;
}

bool readMeta(JsonObjectConst meta, Snapshot& sample) {
  const auto block = jsonField(meta, "block");
  if (!jsonField(meta, "hasIndexingErrors").is<bool>() || jsonField(meta, "hasIndexingErrors").as<bool>() ||
      !jsonField(block, "number").is<uint32_t>())
    return false;
  sample.block = jsonField(block, "number").as<uint32_t>();
  sample.indexedAt = jsonField(block, "timestamp").as<uint32_t>();
  return sample.block != 0;
}

enum class Identity { Unavailable, Absent, Owner, Conflict };

Identity readIdentity(JsonArrayConst accounts) {
  if (accounts.isNull()) return Identity::Unavailable;
  if (!accounts.size()) return Identity::Absent;
  return accounts.size() == 1 && fieldText(accounts[0], "username") == kUsername &&
                 fieldText(accounts[0], "id") == kFounder && fieldText(accounts[0], "user") == kFounder
             ? Identity::Owner
             : Identity::Conflict;
}

bool readOperations(Chain chain, JsonArrayConst hubs, uint32_t at, Operations& ops) {
  if (hubs.size() != 1 || fieldText(hubs[0], "id") != kHubs[chain]) return false;
  const JsonArrayConst rows = hubs[0]["orgConfigs"];
  if (rows.isNull() || rows.size() > kFundLimit) return false;
  std::string_view previous;
  NativeSum gas;
  for (JsonObjectConst row : rows) {
    const auto id = fieldText(row, "orgId");
    const auto stats = jsonField(row, "stats");
    uint64_t count = 0;
    if (!isHexId(id, 32) || id <= previous || !readCounter(jsonField(stats, "totalUserOps"), count) ||
        count > UINT64_MAX - ops.sponsored || !gas.add(fieldText(stats, "totalGasSponsored")))
      return false;
    ops.sponsored += count;
    previous = id;
  }
  ops.indexedAt = at;
  ops.gasNano = gas.nano;
  ops.flags = Known | (rows.size() == kFundLimit ? Bounded : 0);
  ops.gasFlags = gas.flags(rows.size() == kFundLimit);
  return true;
}

bool readProtocol(Chain chain, Reply& reply, int64_t now, ChainData& chainData, Identity& identity, bool& openFresh,
                  WalletSample& wallets, Detail& scratch, const std::atomic<bool>& cancelled) {
  Snapshot sample;
  if (!readMeta(reply.get(Meta).as<JsonObjectConst>(), sample) || !isValid(sample) ||
      (now && sample.indexedAt > now + kClockToleranceSeconds) || sample.block < chainData.protocol.block ||
      sample.indexedAt < chainData.protocol.indexedAt)
    return false;

  const JsonArrayConst orgs = reply.get(Registry);
  if (orgs.size() == 1 && readCounter(orgs[0]["totalOrgs"], sample.organizations)) sample.registryFlags |= 1;
  const JsonArrayConst accounts = reply.get(Accounts);
  if (accounts.size() == 1) identity = readIdentity(accounts[0]["identity"]);
  if (accounts.size() == 1 && readCounter(accounts[0]["totalAccounts"], sample.accounts)) sample.registryFlags |= 2;
  auto& adoption = chainData.adoption;
  if (sample.registryFlags & 1) {
    adoption.organizations = sample.organizations;
    chainData.registryAt = sample.indexedAt;
  }
  if (sample.registryFlags & 2) adoption.accounts = sample.accounts;
  adoption.registryFlags |= sample.registryFlags;
  if (readActivity(reply.get(Activity), sample, wallets)) {
    adoption.indexedAt = sample.indexedAt;
    adoption.block = sample.block;
    adoption.recentWallets = sample.recentWallets;
    adoption.recentFlags = sample.recentFlags;
  }
  if (!(sample.registryFlags & 1) || !(sample.recentFlags & Known))
    LOG_ERR(kTag, "Adoption unavailable on chain %u", unsigned(chain));
  chainData.protocol = sample;

  const JsonArrayConst hubs = reply.get(Hub);
  Fund fund;
  if (readFund(chain, hubs, sample.indexedAt, fund)) {
    chainData.fund = fund;
  } else {
    LOG_ERR(kTag, "Solidarity unavailable on chain %u", unsigned(chain));
  }
  Operations ops;
  if (readOperations(chain, hubs, sample.indexedAt, ops)) {
    chainData.operations = ops;
  } else {
    LOG_ERR(kTag, "Sponsorship unavailable on chain %u", unsigned(chain));
  }
  if (!readTaskCounts(reply, sample, chainData.taskCounts, scratch, cancelled))
    LOG_ERR(kTag, "Task counts unavailable on chain %u", unsigned(chain));
  const auto cash = [&](Section section, CashPaid& target) {
    if (reply.cashRows(section, chain, sample, target, cancelled)) return true;
    LOG_ERR(kTag, "%s unavailable on chain %u", kSections[section], unsigned(chain));
    return false;
  };
  cash(Bounties, chainData.bounties);
  cash(Claims, chainData.claims);
  openFresh = cash(OpenBounties, chainData.openBounties);
  chainData.openPeerBlock = 0;
  return true;
}

[[gnu::noinline]] int makeRequest(Chain chain, Request& request, uint32_t since) {
  InflateReader inflater;
  inflater.init();
  inflater.setSource(reinterpret_cast<const uint8_t*>(PoaQuery), PoaQueryCompressedSize);
  if (!inflater.readExact(reinterpret_cast<uint8_t*>(request.data()), PoaQueryOriginalSize)) {
    LOG_ERR(kTag, "Cannot unpack dashboard operation");
    return -1;
  }
  size_t used = PoaQueryOriginalSize;
  const auto append = [&](const char* format, auto... args) {
    const auto room = request.size() - used;
    const int length = snprintf(request.data() + used, room, format, args...);
    if (length < 0 || size_t(length) >= room) return false;
    used += length;
    return true;
  };
  if (!append("{\"wallet\":\"%s\",\"since\":\"%lu\",\"exclude\":[", kFounder, static_cast<unsigned long>(since)))
    return -1;
  if (chain == Gnosis) {
    for (unsigned i = 0; i < std::size(kHiddenGnosisOrgs); ++i) {
      if (!append("%s\"%s\"", i ? "," : "", kHiddenGnosisOrgs[i])) return -1;
    }
  } else if (!append("\"0x%064x\"", 0u)) {
    // Graph Node does not treat an empty not_in list as an unrestricted filter.
    return -1;
  }
  return append("],\"outsidePin\":[\"%s-%s\"],\"pin\":\"%s-%s\",\"pinned\":%s}}", chain == Arbitrum ? PoaOrgId : "",
                kFounder, PoaOrgId, kFounder, chain == Arbitrum ? "true" : "false")
             ? used
             : -1;
}

bool readAuthority(JsonObjectConst org, bool& ready) {
  const auto authority = jsonField(org, "membershipAuthority");
  ready = false;
  if (authority.isNull()) return !authority.isUnbound();
  const auto bound = jsonField(authority, "isRouterBound");
  if (!isHexId(fieldText(authority, "id"), 20) || !bound.is<bool>()) return false;
  if (!bound.as<bool>()) return true;
  uint64_t cutover;
  ready = readCounter(jsonField(authority, "cutoverAt"), cutover) && cutover != 0;
  return ready;
}

bool acceptedRole(JsonObjectConst row, JsonObjectConst org) {
  const auto subject = jsonField(row, "subject");
  const auto id = fieldText(subject, "subjectId");
  const auto rule = fieldText(row, "ruleKind");
  if (jsonField(row, "accepted") != true || id == fieldText(org, "topHatId") || !isDigits(id) ||
      jsonField(subject, "role")["isUserRole"] == false || rule == "Ban" ||
      fieldText(jsonField(row, "authority"), "id") != fieldText(jsonField(org, "membershipAuthority"), "id"))
    return false;
  // A native ID includes an authority address above the low 64-bit sequence.
  constexpr std::string_view minNative = "18446744073709551616";
  if (id.size() < minNative.size() || (id.size() == minNative.size() && id < minNative)) return false;
  if (rule == "Grant" || jsonField(row, "emailVerified") == true || jsonField(subject, "defaultAllow") == true)
    return true;
  uint64_t quorum, epoch, wearerEpoch;
  return readCounter(jsonField(subject, "vouchConfig")["quorum"], quorum) && quorum &&
         readCounter(jsonField(subject, "vouchConfig")["epoch"], epoch) &&
         readCounter(jsonField(row, "vouchEpoch"), wearerEpoch) && epoch == wearerEpoch &&
         jsonField(row, "vouchCount").is<uint32_t>() && jsonField(row, "vouchCount").as<uint32_t>() >= quorum;
}

bool activeHat(JsonObjectConst row) {
  const auto role = jsonField(row, "role");
  const auto eligibility = jsonField(row, "wearerEligibility");
  return jsonField(row, "isActive") == true && role["isUserRole"] == true && role["hat"]["active"] == true &&
         ((!eligibility.isUnbound() && eligibility.isNull()) ||
          (eligibility["eligible"] == true && eligibility["standing"] == true));
}

void addMember(ParseWorkspace& transfer, std::string_view id, std::string_view name, std::string_view role) {
  for (unsigned i = 0; i < transfer.memberCount; ++i) {
    auto& member = transfer.members[i];
    if (id != view(member.id)) continue;
    if (member.roles != UINT8_MAX) ++member.roles;
    if (!member.role[0]) copyText(member.role, role);
    return;
  }
  if (transfer.memberCount == OrgLimit) {
    transfer.memberBounded = true;
    return;
  }
  auto& member = transfer.members[transfer.memberCount++];
  member = {};
  copyText(member.id, id);
  copyText(member.name, name);
  copyText(member.role, role);
  member.roles = 1;
}

bool readMembers(Chain chain, ParseWorkspace& transfer, Reply& reply, bool v2, bool& bounded) {
  char previous[192]{};
  return reply.rows(v2 ? Roles : Hats, kMemberFetch, bounded, [&](JsonObjectConst row) {
    const auto key = fieldText(row, "id");
    if (key <= view(previous) || key.size() >= sizeof(previous) ||
        key.find_first_not_of("0123456789abcdefx-") != std::string_view::npos ||
        view(row[v2 ? "user" : "wearer"]) != kFounder)
      return false;
    copyText(previous, key);
    const JsonObjectConst org = v2 ? jsonField(row, "organization") : jsonField(row, "role")["organization"];
    const auto id = fieldText(org, "id");
    if (!isHexId(id, 32)) return false;
    if (isPersonalOrgExcluded(chain, id)) return true;
    bool authority;
    if (!readAuthority(org, authority)) return false;
    if (authority == v2 && (v2 ? acceptedRole(row, org) : activeHat(row))) {
      addMember(transfer, id, fieldText(org, "name"),
                v2 ? fieldText(jsonField(row, "subject"), "name") : fieldText(jsonField(row, "role"), "name"));
    }
    return true;
  });
}

void preserveOrg(Org& org, OrgFinance& finance, const ChainData& previous, std::string_view id) {
  for (unsigned i = 0; i < previous.orgCount; ++i) {
    if (id == previous.orgs[i].id) {
      org = previous.orgs[i];
      finance = previous.finance[i];
      return;
    }
  }
  // Value-initialize in place without a large zeroed temporary on the worker stack.
  org.~Org();
  new (&org) Org{};
  finance = {};
}

void clearPersonal(Org& org) {
  org.tasksAt = 0;
  org.historyAt = 0;
  org.ballotsAt = 0;
  org.taskCount = 0;
  org.ballotItems = 0;
  for (auto& vote : org.votes) vote.ballot = Ballot::Unknown;
}

bool refreshMembers(Chain chain, ParseWorkspace& transfer, Reply& reply, ChainData& data, const ChainData& previous) {
  transfer.memberCount = 0;
  transfer.memberBounded = false;
  if (chain == Arbitrum) {
    auto& pin = transfer.members[transfer.memberCount++];
    pin = {};
    copyText(pin.id, PoaOrgId);
    copyText(pin.name, "Poa");
  }
  bool bounded = false;
  if (!readMembers(chain, transfer, reply, true, bounded) || !readMembers(chain, transfer, reply, false, bounded))
    return false;
  bounded |= transfer.memberBounded;
  // Insertion sort for at most six organizations, leaving the pin first.
  const unsigned start = chain == Arbitrum ? 1 : 0;
  for (unsigned i = start + 1; i < transfer.memberCount; ++i) {
    for (unsigned j = i; j > start; --j) {
      auto& a = transfer.members[j - 1];
      auto& b = transfer.members[j];
      const int order = strcmp(a.name, b.name);
      if (order < 0 || (!order && strcmp(a.id, b.id) <= 0)) break;
      std::swap(a, b);
    }
  }
  data.orgCount = transfer.memberCount;
  data.membership = bounded ? Membership::Bounded : Membership::Complete;
  data.membershipAt = data.protocol.indexedAt;
  data.membershipBlock = data.protocol.block;
  for (unsigned i = 0; i < OrgLimit; ++i) {
    auto& org = data.orgs[i];
    auto& finance = data.finance[i];
    if (i >= data.orgCount) {
      org.~Org();
      new (&org) Org{};
      finance = {};
      continue;
    }
    const auto& member = transfer.members[i];
    preserveOrg(org, finance, previous, member.id);
    copyText(org.id, view(member.id));
    copyText(org.name, view(member.name));
    copyText(org.role, view(member.role));
    org.roles = member.roles;
    if (!org.roles) clearPersonal(org);
  }
  if constexpr (DetailedTrace)
    LOG_INF(kTag, "Chain %u personal membership: %u organizations%s", unsigned(chain), unsigned(data.orgCount),
            bounded ? " (bounded)" : "");
  return true;
}

VoteStage stageFor(JsonObjectConst row, VoteMode mode, uint32_t index, uint32_t start, uint32_t end) {
  const auto status = fieldText(row, "status");
  if (status == "Active") {
    if (index < start) return VoteStage::Scheduled;
    return index < end ? VoteStage::Open : VoteStage::Expired;
  }
  if (mode == VoteMode::Hybrid && status == "Executed") return VoteStage::Executed;
  if (status == "Ended" || (mode == VoteMode::Direct && status == "Cleaned")) {
    const auto valid = jsonField(row, "isValid");
    if (valid.is<bool>()) return valid.as<bool>() ? VoteStage::Passed : VoteStage::Failed;
    return VoteStage::Closed;
  }
  return VoteStage::Unknown;
}

Ballot readBallot(JsonArrayConst rows, std::string_view wallet) {
  if (wallet == kNoWallet || rows.isNull() || rows.size() > 1) return Ballot::Unknown;
  if (!rows.size()) return Ballot::Uncast;
  return fieldText(rows[0], "voter") == wallet ? Ballot::Cast : Ballot::Unknown;
}

constexpr unsigned kDetailStart = DetailHeaderBytes + sizeof(ChainData);
constexpr unsigned kDetailPrefix = offsetof(Detail, text);
constexpr const char* kDetailPaths[ChainCount][2] = {
    {"/.crosspoint/poa_dashboard_v6_ar", "/.crosspoint/poa_dashboard_v6_ar.b"},
    {"/.crosspoint/poa_dashboard_v6_gn", "/.crosspoint/poa_dashboard_v6_gn.b"},
};

constexpr size_t kMaxDetailBody = kDetailPrefix + sizeof(Detail::text);
constexpr size_t kMaxSlot = kDetailStart + OrgLimit * DetailEntries * (8 + kMaxDetailBody);

unsigned detailStart(Chain chain, const uint8_t* header) {
  const auto marker = progress_record::readU32(header);
  for (unsigned version = 6; version <= DashboardVersion; ++version)
    if (marker == cacheMarker(chain, version)) return DetailHeaderBytes + summaryBytes(version);
  return 0;
}

unsigned detailSize(const uint8_t (&header)[8], size_t remaining) {
  const unsigned len = progress_record::readU16(header + 4);
  return len > kDetailPrefix && len <= kMaxDetailBody && len <= remaining ? len : 0;
}

enum class DetailRead { Valid, Invalid, IoError };

DetailRead readDetailBody(HalFile& file, const uint8_t (&header)[8], unsigned len, uint32_t block, Detail& item) {
  auto* bytes = reinterpret_cast<uint8_t*>(&item);
  if (file.read(bytes, len) != static_cast<int>(len)) {
    LOG_ERR(kTag, "Cannot read dashboard detail body");
    return DetailRead::IoError;
  }
  const bool valid = item.org == header[6] && item.entry == header[7] && item.block == block && bytes[len - 1] == 0 &&
                     progress_record::readU32(header) == progress_record::crc32(bytes, len) &&
                     item.project[sizeof(item.project) - 1] == 0 && item.symbol[sizeof(item.symbol) - 1] == 0 &&
                     item.payout[sizeof(item.payout) - 1] == 0 && item.bounty[sizeof(item.bounty) - 1] == 0;
  return valid ? DetailRead::Valid : DetailRead::Invalid;
}

[[gnu::noinline]] bool scanDetails(HalFile& file, size_t offset, void* ctx,
                                   bool (*visit)(void*, const uint8_t (&)[8], size_t, unsigned)) {
  const size_t size = file.fileSize();
  if (!size) {
    LOG_ERR(kTag, "Cannot determine dashboard detail slot size");
    return false;
  }
  if (size > kMaxSlot) return true;
  for (unsigned i = 0; i < OrgLimit * DetailEntries && offset + 8 <= size; ++i) {
    uint8_t header[8];
    if (!file.seek(offset) || file.read(header, sizeof(header)) != sizeof(header)) {
      LOG_ERR(kTag, "Cannot read dashboard detail header at %u", unsigned(offset));
      return false;
    }
    // A bad length leaves no safe way to find the next record.
    const unsigned len = detailSize(header, size - offset - sizeof(header));
    if (!len) break;
    if (header[6] < OrgLimit && header[7] < DetailEntries && !visit(ctx, header, offset, len)) return false;
    offset += sizeof(header) + len;
  }
  return true;
}

template <typename Visit>
bool scanDetails(HalFile& file, size_t offset, Visit visit) {
  return scanDetails(file, offset, &visit, [](void* ctx, const uint8_t (&header)[8], size_t position, unsigned len) {
    return (*static_cast<Visit*>(ctx))(header, position, len);
  });
}

struct Details {
  HalFile file;
  Detail& item;
  uint32_t block;
  Chain chain;
  Reply& reply;
  std::array<uint32_t, OrgLimit> written{};
  bool ok = false;

  void save(unsigned org, unsigned entry) {
    written[org] |= 1 << entry;
    if (!ok) return;
    item.org = org;
    item.entry = entry;
    item.block = block;
    const unsigned len = kDetailPrefix + strlen(item.text) + 1;
    uint8_t header[8];
    const auto* bytes = reinterpret_cast<const uint8_t*>(&item);
    progress_record::writeU32(header, progress_record::crc32(bytes, len));
    progress_record::writeU16(header + 4, len);
    header[6] = org;
    header[7] = entry;
    ok = file.write(header, sizeof(header)) == sizeof(header) && file.write(bytes, len) == len;
  }

  Detail& reset() {
    item.~Detail();
    return *new (&item) Detail{};
  }

  void text(const JsonVariantConst source) {
    if (source.is<int32_t>() && reply.readDescription(source, item)) return;
    const auto value = source.as<JsonString>();
    if (!value || !value.size()) return;
    auto& text = item.text;
    item.clipped = value.size() >= sizeof(text);
    const size_t size = item.clipped ? utf8SafeTruncateBuffer(value.c_str(), sizeof(text) - 1) : value.size();
    for (size_t i = 0; i < size; ++i) {
      const auto c = static_cast<unsigned char>(value.c_str()[i]);
      text[i] = c == '\n' ? '\n' : c < ' ' || c == 127 ? ' ' : c;
    }
    text[size] = 0;
  }
};

bool formatUnits(char* out, size_t size, std::string_view raw, unsigned decimals) {
  if (!isDigits(raw) || raw.size() > 78) return false;
  const auto first = raw.find_first_not_of('0');
  if (first == std::string_view::npos)
    raw = "0";
  else
    raw.remove_prefix(first);
  const size_t whole = raw.size() > decimals ? raw.size() - decimals : 0;
  size_t end = raw.size();
  while (end > whole && raw[end - 1] == '0') --end;
  if (std::max(raw.size(), size_t(decimals + 1)) + 2 > size) return false;
  size_t n = 0;
  if (whole) {
    memcpy(out, raw.data(), whole);
    n = whole;
  } else {
    out[n++] = '0';
  }
  if (end > whole) {
    out[n++] = '.';
    for (size_t i = raw.size(); i < decimals; ++i) out[n++] = '0';
    memcpy(out + n, raw.data() + whole, end - whole);
    n += end - whole;
  }
  out[n] = 0;
  return true;
}

bool uint256(std::string_view digits) {
  constexpr std::string_view max = "115792089237316195423570985008687907853269984665640564039457584007913129639935";
  return digits.size() <= max.size() && (digits.size() < max.size() || digits <= max) && isDigits(digits) &&
         (digits.size() == 1 || digits.front() != '0');
}

bool greaterRaw(std::string_view a, std::string_view b) { return a.size() == b.size() ? a > b : a.size() > b.size(); }

// Both operands contain validated decimal digits. The destination may alias a.
[[gnu::noinline]] void subtractRaw(char* result, std::string_view a, std::string_view b) {
  int borrow = 0;
  for (unsigned i = 1; i <= a.size(); ++i) {
    const int digit = a[a.size() - i] - '0' - borrow - (i <= b.size() ? b[b.size() - i] - '0' : 0);
    borrow = digit < 0;
    result[a.size() - i] = '0' + digit + 10 * borrow;
  }
}

// Divide raw share counts with integer decimal arithmetic. Six quotient
// digits correspond to four places after the decimal in the percentage.
uint32_t sharePercent(std::string_view member, std::string_view supply) {
  if (member == "0") return 0;
  if (member == supply) return 1000000;
  char remainder[79], divisor[79];
  const unsigned width = supply.size() + 1;
  memset(remainder, '0', width - member.size());
  memcpy(remainder + width - member.size(), member.data(), member.size());
  divisor[0] = '0';
  memcpy(divisor + 1, supply.data(), supply.size());
  uint32_t result = 0;
  for (unsigned place = 0; place < 6; ++place) {
    memmove(remainder, remainder + 1, width - 1);
    remainder[width - 1] = '0';
    result *= 10;
    while (memcmp(remainder, divisor, width) >= 0) {
      subtractRaw(remainder, {remainder, width}, supply);
      ++result;
    }
  }
  return result;
}

void shareUnits(char (&out)[24], std::string_view raw) {
  // Keep ordinary quantities exact and fit UInt256-scale quantities on one line.
  if (!formatUnits(out, sizeof(out), raw, 18)) {
    snprintf(out, sizeof(out), "%c.%.4se%d", raw.front(), raw.data() + 1, int(raw.size()) - 19);
  }
}

bool readRevenue(Chain chain, JsonObjectConst manager, OrgFinance& finance) {
  if (!isHexId(fieldText(manager, "id"), 20) || fieldText(manager, "id") == kNoWallet) return false;
  const JsonArrayConst rounds = jsonField(manager, "distributions");
  uint64_t counter;
  if (rounds.isNull() || rounds.size() >= kFundLimit ||
      !readCounter(jsonField(manager, "distributionCounter"), counter) ||
      counter != (rounds.size() ? rounds.size() + 1 : 0))
    return false;
  NativeSum paid, claimable;
  unsigned expected = 0;
  char difference[79];
  for (const JsonObjectConst row : rounds) {
    uint64_t ordinal;
    Address token;
    auto claimed = fieldText(row, "totalClaimed");
    auto allocated = fieldText(row, "totalAmount");
    const auto status = fieldText(row, "status");
    if (!readCounter(jsonField(row, "distributionId"), ordinal) || ordinal != ++expected ||
        !readAddress(fieldText(row, "payoutToken"), token) || !uint256(claimed) || !uint256(allocated) ||
        allocated == "0" || greaterRaw(claimed, allocated) || (status != "Active" && status != "Finalized"))
      return false;
    const auto* asset = payoutToken(chain, token);
    if ((!asset || !asset->cash) && !(chain == Gnosis && token == Address{})) continue;
    const unsigned decimals = asset ? asset->decimals : 18;
    if (!paid.add(claimed, decimals)) return false;
    if (status != "Active") continue;
    // Subtract before converting to cached nanodollars, including when the
    // allocation and claim differ only in the least significant digits.
    const unsigned size = allocated.size();
    subtractRaw(difference, allocated, claimed);
    unsigned first = 0;
    while (first + 1 < size && difference[first] == '0') ++first;
    if (!claimable.add({difference + first, size - first}, decimals)) return false;
  }
  finance.nano[OrgFinance::Claimed] = paid.displayNano();
  finance.nano[OrgFinance::Claimable] = claimable.displayNano();
  return true;
}

void readFinance(Chain chain, JsonObjectConst record, JsonObjectConst user, ChainData& data, unsigned index,
                 FinancePlan& plan) {
  const auto id = fieldText(record, "id");
  if (id != data.orgs[index].id) return;
  auto& finance = data.finance[index];
  const OrgFinance::Stamp stamp{data.protocol.indexedAt, data.protocol.block};
  if (readRevenue(chain, jsonField(record, "paymentManager"), finance)) finance.stamps[OrgFinance::Revenue] = stamp;
  Address executor, pool;
  if (plan.hash[0] && readAddress(fieldText(jsonField(record, "executorContract"), "id"), executor) &&
      executor != Address{} && readAddress(fieldText(jsonField(record, "taskManager"), "id"), pool) &&
      pool != Address{}) {
    plan.pots[index] = {plan.add(executor), plan.add(pool)};
  }

  if (!scopedUser(user, id)) return;
  const auto member = fieldText(user, "participationTokenBalance");
  const auto supply = fieldText(jsonField(record, "participationToken"), "totalSupply");
  if (!uint256(member) || !uint256(supply) || greaterRaw(member, supply)) return;
  finance.share = sharePercent(member, supply);
  shareUnits(finance.member, member);
  shareUnits(finance.supply, supply);
  finance.stamps[OrgFinance::Shares] = stamp;
}

void bountyDetails(Chain chain, JsonObjectConst row, Detail& item) {
  Address token;
  const auto amount = fieldText(row, "bountyPayout");
  if (!readAddress(fieldText(row, "bountyToken"), token) || token == Address{} ||
      amount.find_first_not_of('0') == std::string_view::npos)
    return;
  const auto* known = payoutToken(chain, token);
  if (!formatUnits(item.bounty + 1, sizeof(item.bounty) - 7, amount, known ? known->decimals : 0)) return;
  item.bounty[0] = ChainScopedBounty;
  item.unknownBounty = !known;
  if (known) {
    const auto n = strlen(item.bounty);
    snprintf(item.bounty + n, sizeof(item.bounty) - n, " %s", known->symbol);
  }
}

bool isMetadataFor(std::string_view cid, std::string_view hash) {
  if (cid.size() != 46 || !isHexId(hash, 32)) return false;
  constexpr std::string_view alphabet = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
  uint8_t bytes[34]{};
  for (const char c : cid) {
    const auto p = alphabet.find(c);
    if (p == std::string_view::npos) return false;
    unsigned carry = p;
    for (size_t i = sizeof(bytes); i; --i) {
      carry += 58u * bytes[i - 1];
      bytes[i - 1] = carry;
      carry >>= 8;
    }
    if (carry) return false;
  }
  if (bytes[0] != 0x12 || bytes[1] != 0x20) return false;
  constexpr char hex[] = "0123456789abcdef";
  for (size_t i = 2; i < sizeof(bytes); ++i) {
    if (hex[bytes[i] >> 4] != hash[2 * i - 2] || hex[bytes[i] & 15] != hash[2 * i - 1]) return false;
  }
  return true;
}

void taskDetail(JsonObjectConst row, std::string_view symbol, Details& details, Reply& reply, unsigned org,
                unsigned entry) {
  auto& item = details.reset();
  copyText(item.project, fieldText(jsonField(row, "project"), "title"));
  if (formatUnits(item.payout, sizeof(item.payout), fieldText(row, "payout"), 18)) copyText(item.symbol, symbol);
  bountyDetails(details.chain, row, item);
  uint32_t deadline = 0;
  readTime(jsonField(row, "claimDeadline"), kMaxEpoch, item.date);
  if (readTime(jsonField(row, "absoluteDeadline"), kMaxEpoch, deadline) && (!item.date || deadline < item.date))
    item.date = deadline;
  item.hardDate = item.date != 0;
  const auto id = fieldText(row, "id");
  const auto matches = [id](JsonVariantConst metadata, std::string_view hash) {
    const auto key = fieldText(metadata, "id");
    return key.size() == id.size() + 47 && key.substr(0, id.size()) == id && key[id.size()] == '-' &&
           isMetadataFor(key.substr(id.size() + 1), hash);
  };
  const auto set = [&](JsonVariantConst metadata, bool submission) {
    item.submission = submission;
    details.text(jsonField(metadata, "description"));
    if (!item.hardDate) readTime(jsonField(metadata, "dueDate"), kMaxEpoch, item.date);
  };
  const auto original = fieldText(row, "metadataHash");
  const auto linked = jsonField(row, "metadata");
  if (matches(linked, original)) {
    set(linked, false);
  } else if (fieldText(row, "status") == "Submitted") {
    if (matches(linked, fieldText(row, "submissionHash"))) set(linked, true);
    // Graph indexes both CID versions. Prefer the original even if the
    // submitted document contains a copied description, as the editor does.
    reply.findOriginal(id, [&](JsonObjectConst metadata) {
      if (!matches(metadata, original)) return false;
      item.text[0] = 0;
      item.clipped = false;
      item.date = item.hardDate ? item.date : 0;
      set(metadata, false);
      return true;
    });
  }
  if (entry >= ReviewEntry) {
    // The task brief and the work sent for review are separate indexed fields.
    // The query aliases submission to description to stream it through the same SD-backed reader.
    const auto proof = jsonField(jsonField(row, "latestSubmission"), "metadata");
    const auto work = jsonField(proof, "description");
    const size_t used = strlen(item.text);
    if (work.is<int32_t>() && used + 4 < sizeof(item.text) && matches(proof, fieldText(row, "submissionHash"))) {
      const size_t marker = used + (used ? 2 : 0);
      const size_t start = marker + 1;
      if (reply.readDescription(work, item, start) && item.text[start]) {
        if (used) memcpy(item.text + used, "\n\n", 2);
        item.text[marker] = SubmittedWorkMarker;
      }
    }
    char title[sizeof(Task::title)]{};
    copyText(title, fieldText(row, "title"));
    const size_t prefix = strlen(title) + 1;
    const size_t size = strlen(item.text);
    const size_t room = sizeof(item.text) - prefix - 1;
    const size_t keep = size > room ? utf8SafeTruncateBuffer(item.text, room) : size;
    memmove(item.text + prefix, item.text, keep);
    memcpy(item.text, title, prefix - 1);
    item.text[prefix - 1] = '\n';
    item.text[prefix + keep] = 0;
    item.clipped |= size > keep;
  }
  details.save(org, entry);
}

struct Proposal {
  JsonObjectConst row;
  uint64_t id = 0;
  uint32_t block = 0;
  uint32_t start = 0;
  uint32_t end = 0;
  VoteMode mode = VoteMode::Unknown;
  VoteStage stage = VoteStage::Unknown;
};

bool readProposal(JsonObjectConst row, VoteMode mode, const Snapshot& sample, Proposal& proposal) {
  uint64_t block;
  if (!readCounter(jsonField(row, "proposalId"), proposal.id) ||
      !readCounter(jsonField(row, "createdAtBlock"), block) || !block || block > sample.block ||
      !readTime(jsonField(row, "startTimestamp"), kMaxEpoch, proposal.start) ||
      !readTime(jsonField(row, "endTimestamp"), kMaxEpoch, proposal.end) || proposal.start >= proposal.end ||
      !jsonField(row, "title").is<JsonString>())
    return false;
  proposal.row = row;
  proposal.block = block;
  proposal.mode = mode;
  proposal.stage = stageFor(row, mode, sample.indexedAt, proposal.start, proposal.end);
  return proposal.stage != VoteStage::Unknown;
}

struct ProposalPage {
  std::array<Proposal, OpenLimit> soonest{};
  Proposal latest{};
  Proposal executed{};
  Proposal direct{};
  uint8_t openCount = 0;
  bool bounded = false;
};

bool readMode(JsonVariantConst contract, VoteMode mode, const Snapshot& sample, ProposalPage& page) {
  if (contract.isNull()) return !contract.isUnbound();
  const JsonArrayConst open = jsonField(contract, "open");
  const JsonArrayConst latest = jsonField(contract, "latest");
  if (!isHexId(fieldText(contract, "id"), 20) || open.isNull() || open.size() > kVoteFetch || latest.isNull() ||
      latest.size() > 1 || (open.size() && !latest.size()))
    return false;
  uint32_t previousEnd = 0;
  for (size_t i = 0; i < open.size(); ++i) {
    Proposal current;
    if (!readProposal(open[i], mode, sample, current) || current.end < previousEnd) return false;
    previousEnd = current.end;
    if (current.stage != VoteStage::Open) continue;
    bool duplicate = false;
    for (size_t j = 0; j < i && !duplicate; ++j)
      duplicate = fieldText(open[j], "proposalId") == fieldText(open[i], "proposalId");
    if (duplicate) continue;
    ++page.openCount;
    for (auto& slot : page.soonest) {
      if (!slot.end || current.end < slot.end) std::swap(slot, current);
      if (!current.end) break;
    }
  }
  page.bounded |= open.size() == kVoteFetch;
  if (latest.size()) {
    Proposal current;
    if (!readProposal(latest[0], mode, sample, current) || (current.stage == VoteStage::Open && !open.size()))
      return false;
    if (current.block > page.latest.block) page.latest = current;
    if (mode == VoteMode::Direct) page.direct = current;
  }
  if (mode == VoteMode::Hybrid) {
    const JsonArrayConst executed = jsonField(contract, "executed");
    if (executed.isNull() || executed.size() > 1) return false;
    if (executed.size() &&
        (!readProposal(executed[0], mode, sample, page.executed) || page.executed.stage != VoteStage::Executed))
      return false;
  }
  return true;
}

void saveVote(Org& org, const Proposal& indexed, const char* wallet, Details& details, unsigned index, unsigned entry) {
  auto& vote = org.votes[entry];
  copyText(vote.title, fieldText(indexed.row, "title"));
  vote.startAt = indexed.start;
  vote.endAt = indexed.end;
  vote.mode = indexed.mode;
  vote.stage = indexed.stage;
  vote.ballot = readBallot(jsonField(indexed.row, "votes"), wallet);
  details.reset();
  details.text(jsonField(indexed.row, "metadata")["description"]);
  details.save(index, VoteEntry + entry);
}

bool readGovernance(JsonObjectConst record, const Snapshot& sample, const char* wallet, Org& org, Details& details,
                    unsigned index) {
  ProposalPage page;
  if (!readMode(jsonField(record, "hybridVoting"), VoteMode::Hybrid, sample, page) ||
      !readMode(jsonField(record, "directDemocracyVoting"), VoteMode::Direct, sample, page))
    return false;
  org.governanceAt = sample.indexedAt;
  org.openCount = page.openCount | (page.bounded ? 0x80 : 0);
  org.voteItems = std::min<uint8_t>(page.openCount, OpenLimit);
  org.votes = {};
  for (unsigned i = 0; i < org.voteItems; ++i) saveVote(org, page.soonest[i], wallet, details, index, i);
  if (!org.voteItems && page.latest.end) {
    org.voteItems = 1;
    const auto& proposal = page.executed.end ? page.executed : page.latest;
    saveVote(org, proposal, wallet, details, index, 0);
    if (proposal.mode == VoteMode::Hybrid && page.direct.end &&
        (jsonField(page.direct.row, "metadata")["description"].is<int32_t>() ||
         !fieldText(jsonField(page.direct.row, "metadata"), "description").empty())) {
      org.voteItems = 2;
      saveVote(org, page.direct, wallet, details, index, 1);
    }
  }
  return true;
}

using OrgSymbols = char[OrgLimit][sizeof(Detail::symbol)];

bool readReview(Reply& reply, const Snapshot& sample, ChainData& data, uint8_t matching, Details& details,
                const OrgSymbols& symbols) {
  std::array<uint8_t, OrgLimit> count{};
  bool bounded = false;
  char previous[90]{};
  // Validate the entire count sample before writing detail records. A malformed
  // scan leaves the previous review count and its SD records eligible for carry.
  if (!reply.rows(Review, kReviewFetch, bounded, [&](JsonObjectConst row) {
        const auto id = fieldText(row, "id");
        const auto manager = fieldText(row, "taskManager");
        if (id <= view(previous) || id.size() >= sizeof(previous) || !isHexId(manager, 20) ||
            !jsonField(row, "title").is<JsonString>() || fieldText(row, "status") != "Submitted" ||
            jsonField(row, "project")["deleted"] != false)
          return false;
        copyText(previous, id);
        return true;
      }))
    return false;
  if (!reply.rows(Review, kReviewFetch, bounded, [&](JsonObjectConst row) {
        const auto manager = fieldText(row, "taskManager");
        for (unsigned i = 0; i < data.orgCount; ++i) {
          if (!(matching & (1 << i)) || manager != view(data.orgs[i].manager)) continue;
          const unsigned entry = count[i]++;
          if (entry < ReviewItemLimit) taskDetail(row, symbols[i], details, reply, i, ReviewEntry + entry);
        }
        return true;
      })) {
    details.ok = false;
    return false;
  }
  for (unsigned i = 0; i < data.orgCount; ++i) {
    if (!(matching & (1 << i)) || !data.orgs[i].manager[0]) continue;
    auto& org = data.orgs[i];
    org.reviewCount = count[i] | (count[i] ? ReviewCached : 0) | (bounded ? ReviewBounded : 0);
    org.reviewAt = sample.indexedAt;
  }
  return true;
}

bool readTasks(JsonArrayConst rows, std::string_view manager, const Snapshot& sample, Org& org, std::string_view symbol,
               Details& details, Reply& reply, unsigned index) {
  if (rows.isNull() || rows.size() > TaskLimit + 1u) return false;
  uint32_t previous = sample.indexedAt;
  for (size_t i = 0; i < rows.size(); ++i) {
    const auto row = rows[i];
    const auto state = fieldText(row, "status");
    uint32_t assigned, submitted;
    if (fieldText(row, "id").empty() || !jsonField(row, "project")["deleted"].is<bool>() || !isHexId(manager, 20) ||
        fieldText(row, "taskManager") != manager || fieldText(row, "assignee") != kFounder ||
        !jsonField(row, "title").is<JsonString>() || !readTime(jsonField(row, "assignedAt"), previous, assigned) ||
        (state != "Assigned" && state != "Submitted") ||
        (state == "Submitted" && !readTime(jsonField(row, "submittedAt"), sample.indexedAt, submitted)))
      return false;
    previous = assigned;
    for (size_t j = 0; j < i; ++j) {
      if (fieldText(row, "id") == fieldText(rows[j], "id")) return false;
    }
  }
  org.tasksAt = sample.indexedAt;
  org.taskCount = rows.size();
  org.tasks = {};
  for (unsigned i = 0; i < std::min<unsigned>(org.taskCount, TaskLimit); ++i) {
    const auto row = rows[i];
    auto& task = org.tasks[i];
    taskDetail(row, symbol, details, reply, index, TaskEntry + i);
    copyText(task.title, fieldText(row, "title"));
    task.projectDeleted = jsonField(row, "project")["deleted"].as<bool>();
    readTime(jsonField(row, "assignedAt"), sample.indexedAt, task.assignedAt);
    if (fieldText(row, "status") == "Submitted") {
      task.state = TaskState::Submitted;
      readTime(jsonField(row, "submittedAt"), sample.indexedAt, task.submittedAt);
    }
  }
  return true;
}

bool checkBallots(JsonArrayConst rows, const char* contract, const Snapshot& sample, const Org& org) {
  if (rows.isNull() || rows.size() > BallotLimit) return false;
  uint32_t previous = sample.indexedAt;
  for (const auto row : rows) {
    uint32_t at;
    if (fieldText(row, "voter") != kFounder ||
        fieldText(jsonField(row, "proposal")[contract]["organization"], "id") != org.id ||
        !jsonField(row, "proposal")["title"].is<JsonString>() || !readTime(jsonField(row, "votedAt"), previous, at))
      return false;
    previous = at;
  }
  return true;
}

bool readBallots(JsonObjectConst user, const Snapshot& sample, Org& org, Details& details, unsigned index) {
  const JsonArrayConst hybrid = jsonField(user, "hybridVotes");
  const JsonArrayConst direct = jsonField(user, "ddvVotes");
  if (!checkBallots(hybrid, "hybridVoting", sample, org) || !checkBallots(direct, "directDemocracyVoting", sample, org))
    return false;
  org.ballotsAt = sample.indexedAt;
  org.ballots = {};
  org.ballotItems = std::min<size_t>(BallotLimit, hybrid.size() + direct.size());
  size_t h = 0, d = 0;
  for (unsigned i = 0; i < org.ballotItems; ++i) {
    uint32_t a = 0, b = 0;
    readTime(hybrid[h]["votedAt"], sample.indexedAt, a);
    readTime(direct[d]["votedAt"], sample.indexedAt, b);
    auto& ballot = org.ballots[i];
    ballot.mode = a >= b ? VoteMode::Hybrid : VoteMode::Direct;
    ballot.votedAt = std::max(a, b);
    const auto proposal = (a >= b ? hybrid[h++] : direct[d++])["proposal"];
    copyText(ballot.title, fieldText(proposal, "title"));
    details.reset();
    details.text(jsonField(proposal, "metadata")["description"]);
    details.save(index, BallotEntry + i);
  }
  return true;
}

bool readOrg(JsonObjectConst record, const Snapshot& sample, const char* wallet, Org& org, Details& details,
             unsigned index, uint32_t since) {
  if (fieldText(record, "id") != org.id) return false;
  if (const auto name = fieldText(record, "name"); !name.empty()) copyText(org.name, name);
  const auto metadata = jsonField(record, "metadata");
  const JsonArrayConst activity = jsonField(record, "activity");
  if (!metadata.isUnbound() && (metadata.isNull() || !jsonField(metadata, "description").isUnbound()) &&
      !activity.isNull() && (!activity.size() || !activity[0]["lastActiveAt"].isUnbound())) {
    auto& about = details.reset();
    readTime(activity[0]["lastActiveAt"], sample.indexedAt, about.date);
    details.text(jsonField(metadata, "description"));
    if (jsonField(metadata, "useTokenSymbol") == true)
      copyText(about.symbol, fieldText(jsonField(record, "participationToken"), "symbol"));
    if (about.text[0] || about.date)
      details.save(index, AboutEntry);
    else
      details.written[index] |= 1 << AboutEntry;
    org.detailBlock = sample.block;
  }
  if (sample.indexedAt >= since && !readGovernance(record, sample, wallet, org, details, index))
    LOG_ERR(kTag, "Governance unavailable for %s", org.name);
  if (jsonField(record, "taskManager").isUnbound()) return false;
  if (jsonField(record, "taskManager").isNull()) {
    org.manager[0] = 0;
    org.tasksAt = 0;
    org.taskCount = 0;
    org.reviewAt = sample.indexedAt;
    org.reviewCount = 0;
    return true;
  }
  const auto manager = fieldText(jsonField(record, "taskManager"), "id");
  if (!isHexId(manager, 20)) return false;
  if (manager != view(org.manager)) {
    org.reviewAt = 0;
    org.reviewCount = 0;
    org.tasksAt = 0;
    org.taskCount = 0;
    copyText(org.manager, manager);
  }
  return true;
}

void readPerson(JsonObjectConst user, const Snapshot& sample, Org& org, std::string_view symbol, Details& details,
                Reply& reply, unsigned index) {
  if (!org.roles || !scopedUser(user, org.id)) return;
  uint64_t votes, completed;
  if (readCounter(jsonField(user, "totalVotes"), votes) &&
      readCounter(jsonField(user, "totalTasksCompleted"), completed)) {
    org.historyAt = sample.indexedAt;
    org.votesCast = votes;
    org.completed = completed;
  }
  if (!readTasks(jsonField(user, "assignedTasks"), view(org.manager), sample, org, symbol, details, reply, index))
    LOG_ERR(kTag, "Claimed tasks unavailable for %s", org.name);
  if (!readBallots(user, sample, org, details, index)) LOG_ERR(kTag, "Ballots unavailable for %s", org.name);
}

bool carryDetails(int slot, const ChainData& previous, const ChainData& current, Details& details) {
  std::array<uint8_t, OrgLimit> remap;
  remap.fill(OrgLimit);
  std::array<uint32_t, OrgLimit> retained{};
  for (unsigned j = 0; j < previous.orgCount; ++j) {
    const auto& old = previous.orgs[j];
    for (unsigned i = 0; i < current.orgCount; ++i) {
      const auto& org = current.orgs[i];
      if (view(org.id) != old.id) continue;
      remap[j] = i;
      uint32_t mask = org.detailBlock == old.detailBlock ? 1 << AboutEntry : 0;
      if (org.tasksAt && org.tasksAt == old.tasksAt)
        mask |= ((1 << std::min<unsigned>(org.taskCount, TaskLimit)) - 1) << TaskEntry;
      if (org.governanceAt && org.governanceAt == old.governanceAt) mask |= ((1 << org.voteItems) - 1) << VoteEntry;
      if (org.ballotsAt && org.ballotsAt == old.ballotsAt) mask |= ((1 << org.ballotItems) - 1) << BallotEntry;
      if (org.reviewAt && org.reviewAt == old.reviewAt) mask |= ((1U << reviewItems(org)) - 1) << ReviewEntry;
      retained[j] = mask & ~details.written[i];
      break;
    }
  }
  if (std::none_of(retained.begin(), retained.end(), [](uint32_t mask) { return mask != 0; })) return true;
  auto file = Storage.open(kDetailPaths[details.chain][slot], O_RDONLY);
  uint8_t header[DetailHeaderBytes];
  bool ok = file && file.read(header, sizeof(header)) == sizeof(header);
  const auto* bytes = reinterpret_cast<const uint8_t*>(&previous);
  const auto start = ok ? detailStart(details.chain, header) : 0;
  if (start && progress_record::readU32(header + 8) == progress_record::crc32(bytes, start - DetailHeaderBytes)) {
    ok = scanDetails(file, start, [&](const uint8_t (&record)[8], size_t, unsigned len) {
      const auto org = record[6];
      const auto entry = record[7];
      const uint32_t bit = 1U << entry;
      if (!(retained[org] & bit)) return true;
      const auto read = readDetailBody(file, record, len, previous.protocol.block, details.item);
      if (read == DetailRead::IoError) return false;
      if (read == DetailRead::Valid) {
        details.save(remap[org], entry);
        retained[org] &= ~bit;
      }
      return details.ok;
    });
  }
  return file && file.close() && ok;
}
}  // namespace

bool isValid(const Snapshot& snapshot) {
  return snapshot.block && snapshot.indexedAt >= kMinEpoch && snapshot.indexedAt < kMaxEpoch;
}

bool isPersonalOrgExcluded(Chain chain, std::string_view id) {
  return chain == Gnosis && std::any_of(std::begin(kHiddenGnosisOrgs), std::end(kHiddenGnosisOrgs),
                                        [id](const char* hidden) { return id == hidden; });
}

void setPoaPin(ChainData& data) {
  if (data.orgCount) return;
  data.orgCount = 1;
  copyText(data.orgs[0].id, PoaOrgId);
  copyText(data.orgs[0].name, "Poa");
  copyText(data.orgs[0].manager, kPoaTaskManager);
}

const char* detailCache(Chain chain, int slot) { return kDetailPaths[chain][slot]; }

bool loadDetail(Chain chain, int slot, unsigned org, unsigned entry, uint32_t block, DetailIndex& index,
                Detail& detail) {
  if (slot < 0) return false;
  auto& offset = index.offsets[org][entry];
  if (index.loaded && !offset) return false;
  auto file = Storage.open(detailCache(chain, slot), O_RDONLY);
  if (!file) {
    LOG_ERR(kTag, "Cannot open dashboard detail slot for chain %u", unsigned(chain));
    return false;
  }
  if (!index.loaded && !offset) {
    uint8_t marker[4];
    const auto start = file.read(marker, sizeof(marker)) == sizeof(marker) ? detailStart(chain, marker) : 0;
    index.loaded = start && scanDetails(file, start, [&](const uint8_t (&record)[8], size_t position, unsigned) {
                     auto& location = index.offsets[record[6]][record[7]];
                     if (!location) location = position;
                     return true;
                   });
  }
  uint8_t header[8];
  const size_t size = file.fileSize();
  const auto len = offset && size <= kMaxSlot && offset + sizeof(header) <= size && file.seek(offset) &&
                           file.read(header, sizeof(header)) == sizeof(header) && header[6] == org && header[7] == entry
                       ? detailSize(header, size - offset - sizeof(header))
                       : 0;
  const bool found = len && readDetailBody(file, header, len, block, detail) == DetailRead::Valid;
  return file.close() && found;
}

namespace {
using BodySizes = std::array<size_t, ChainCount>;
using Since = std::array<uint32_t, ChainCount>;

[[gnu::noinline]] void fetchBodies(const Dashboard& previous, int64_t now, Since& since, BodySizes& sizes,
                                   const std::atomic<bool>& cancelled) {
  const bool clockPlausible = now >= kMinEpoch && now < kMaxEpoch;
  // Keep only the POST buffer alongside TLS. The snapshot and parsing workspace
  // are fallible allocations made after both HTTPS clients have closed.
  auto request = makeUniqueNoThrow<Request>();
  if (!request) {
    LOG_ERR(kTag, "Cannot allocate %u-byte POST buffer", unsigned(sizeof(Request)));
    return;
  }
  for (const auto chain : {Arbitrum, Gnosis}) {
    if (cancelled.load() || !hasActiveStationWifiConnection()) break;
    // Allow an indexing lag margin, then evaluate openings against _meta.
    const auto lower = clockPlausible ? uint32_t(now - 86400) : previous[chain].protocol.indexedAt;
    since[chain] = std::max(lower, previous[chain].protocol.indexedAt);
    const int length = makeRequest(chain, *request, since[chain]);
    if (length <= 0) {
      LOG_ERR(kTag, "Cannot build dashboard POST");
      continue;
    }
    auto temp = Storage.open(kSpool[chain], O_WRONLY | O_CREAT | O_TRUNC);
    if (!temp) {
      LOG_ERR(kTag, "Cannot stage GraphQL response on SD");
      continue;
    }
    const size_t size = post(kEndpoints[chain], chain, request->data(), length, temp, cancelled);
    if (temp.close()) sizes[chain] = size;
  }
}

[[gnu::noinline]] uint8_t parseBodies(std::unique_ptr<Dashboard>& incoming, const Dashboard& previous,
                                      const std::array<int8_t, ChainCount>& slots, int64_t now, const Since& since,
                                      const BodySizes& sizes, FinancePlan* plans, uint8_t& staged,
                                      const std::atomic<bool>& cancelled) {
  const bool clockPlausible = now >= kMinEpoch && now < kMaxEpoch;
  incoming = makeUniqueNoThrow<Dashboard>(previous);
  auto transfer = makeUniqueNoThrow<ParseWorkspace>();
  if (!incoming || !transfer) {
    LOG_ERR(kTag, "Cannot allocate dashboard parse workspace (%u + %u bytes)", unsigned(sizeof(Dashboard)),
            unsigned(sizeof(ParseWorkspace)));
    return 0;
  }
  auto& result = *incoming;
  std::array<Identity, ChainCount> identities{};
  std::array<Envelope, ChainCount> envelopes{};
  uint8_t updated = 0;
  uint8_t openUpdated = 0;
  for (const auto chain : {Arbitrum, Gnosis}) {
    if (cancelled.load()) return 0;
    const auto size = sizes[chain];
    if (!size) continue;
    auto file = Storage.open(kSpool[chain], O_RDONLY);
    if (!file || file.fileSize() != size) {
      if (file) file.close();
      LOG_ERR(kTag, "Incomplete staged response on chain %u", unsigned(chain));
      continue;
    }
    Reply reply(file, envelopes[chain]);
    bool openFresh = false;
    const bool parsed = reply.index(size, envelopes[chain]) && reply.open() &&
                        readProtocol(chain, reply, clockPlausible ? now : 0, result[chain], identities[chain],
                                     openFresh, transfer->wallets[chain], transfer->detail, cancelled);
    if (file.close() && parsed && !reply.ioFailed()) {
      updated |= 1 << chain;
      if (openFresh) openUpdated |= 1 << chain;
      LOG_INF(kTag, "Chain %u indexed block %lu", unsigned(chain),
              static_cast<unsigned long>(result[chain].protocol.block));
    } else {
      identities[chain] = Identity::Unavailable;
      LOG_ERR(kTag, "GraphQL response rejected for chain %u", unsigned(chain));
    }
  }
  auto& arb = result[Arbitrum];
  auto& gnosis = result[Gnosis];
  if (openUpdated == 3) {
    arb.openPeerBlock = gnosis.protocol.block;
    gnosis.openPeerBlock = arb.protocol.block;
  }
  if (updated == 3 && (arb.protocol.recentFlags & gnosis.protocol.recentFlags & Known)) {
    const auto& first = transfer->wallets[Arbitrum];
    const auto& second = transfer->wallets[Gnosis];
    const auto end = first.begin() + arb.adoption.recentWallets;
    arb.walletUnion = arb.adoption.recentWallets;
    for (unsigned i = 0; i < gnosis.adoption.recentWallets; ++i) {
      if (std::find(first.begin(), end, second[i]) == end) ++arb.walletUnion;
    }
    arb.walletBlocks = {arb.adoption.block, gnosis.adoption.block};
  }
  for (const auto chain : {Arbitrum, Gnosis}) {
    if (cancelled.load()) break;
    if (!(updated & (1 << chain))) continue;
    auto file = Storage.open(kSpool[chain], O_RDONLY);
    if (!file || file.fileSize() != sizes[chain]) {
      if (file) file.close();
      LOG_ERR(kTag, "Cannot reopen staged response for chain %u", unsigned(chain));
      continue;
    }
    Reply reply(file, envelopes[chain]);
    if (!reply.open()) {
      file.close();
      LOG_ERR(kTag, "Cannot parse staged response errors for chain %u", unsigned(chain));
      continue;
    }
    auto& data = result[chain];
    const auto& sample = data.protocol;
    auto* plan = plans ? &plans[chain] : nullptr;
    if (plan) {
      const auto hash = view(reply.get(Meta)["block"]["hash"]);
      if (isHexId(hash, 32)) copyText(plan->hash, hash);
    }
    const auto other = chain == Arbitrum ? Gnosis : Arbitrum;
    const auto identity = identities[chain];
    const bool owner =
        identity == Identity::Owner || (identity == Identity::Absent && identities[other] == Identity::Owner);
    const bool disproven = identity == Identity::Conflict ||
                           (identity == Identity::Absent && identities[other] != Identity::Unavailable && !owner);
    if (disproven) {
      data.membership = Membership::NoIdentity;
      data.membershipBlock = sample.block;
      data.membershipAt = sample.indexedAt;
      data.orgCount = chain == Arbitrum ? 1 : 0;
      for (unsigned i = data.orgCount; i < OrgLimit; ++i) {
        data.orgs[i].~Org();
        new (&data.orgs[i]) Org{};
        data.finance[i] = {};
      }
      if (chain == Arbitrum) {
        auto& pin = data.orgs[0];
        pin.roles = 0;
        pin.role[0] = 0;
        clearPersonal(pin);
        data.finance[0].stamps[OrgFinance::Shares] = {};
      }
    }
    const bool membershipFresh = owner && refreshMembers(chain, *transfer, reply, data, previous[chain]);
    if (owner && !membershipFresh) LOG_ERR(kTag, "Membership unavailable on chain %u", unsigned(chain));
    if (membershipFresh) reply.indexOriginals(transfer->originals);

    const int next = slots[chain] == 0 ? 1 : 0;
    Details details{Storage.open(detailCache(chain, next), O_RDWR | O_CREAT | O_TRUNC), transfer->detail, sample.block,
                    chain, reply};
    uint8_t empty[DetailHeaderBytes]{};
    details.ok = details.file && details.file.write(empty, sizeof(empty)) == sizeof(empty) &&
                 details.file.write(&data, sizeof(data)) == sizeof(data);
    uint8_t reviewed = 0;
    OrgSymbols symbols{};
    if (chain == Arbitrum && (owner || disproven || !data.orgs[0].governanceAt)) {
      auto& org = data.orgs[0];
      const auto record = reply.get(Pin).as<JsonObjectConst>();
      auto& symbol = symbols[0];
      if (jsonField(record, "metadata")["useTokenSymbol"] == true)
        copyText(symbol, fieldText(jsonField(record, "participationToken"), "symbol"));
      if (readOrg(record, sample, owner ? kFounder : kNoWallet, org, details, 0, since[chain])) reviewed |= 1;
      if (plan) {
        const JsonArrayConst holder = jsonField(record, "holder");
        readFinance(chain, record, owner && holder.size() == 1 ? holder[0].as<JsonObjectConst>() : JsonObjectConst{},
                    data, 0, *plan);
      }
      if (membershipFresh && org.roles)
        readPerson(reply.get(PinUser).as<JsonObjectConst>(), sample, org, symbol, details, reply, 0);
    }
    if (membershipFresh) {
      const unsigned first = chain == Arbitrum ? 1 : 0;
      const auto holdersBefore = plan ? plan->count : 0;
      bool bounded = false;
      char previousId[112]{};
      const bool complete = reply.rows(People, kPeopleFetch, bounded, [&](JsonObjectConst user) {
        if (cancelled.load()) return false;
        const auto id = fieldText(user, "id");
        const JsonObjectConst record = jsonField(user, "organization");
        const auto orgId = fieldText(record, "id");
        if (id <= view(previousId) || id.size() >= sizeof(previousId) || !scopedUser(user, orgId)) return false;
        copyText(previousId, id);
        for (unsigned i = first; i < data.orgCount; ++i) {
          auto& org = data.orgs[i];
          if (orgId != view(org.id)) continue;
          if (readOrg(record, sample, kFounder, org, details, i, since[chain])) reviewed |= 1 << i;
          const auto symbol = jsonField(record, "metadata")["useTokenSymbol"] == true
                                  ? fieldText(jsonField(record, "participationToken"), "symbol")
                                  : std::string_view{};
          copyText(symbols[i], symbol);
          readPerson(user, sample, org, symbol, details, reply, i);
          if (plan) readFinance(chain, record, user, data, i, *plan);
          break;
        }
        return true;
      });
      if (!complete || bounded) {
        LOG_ERR(kTag, "Organization detail sample incomplete on chain %u", unsigned(chain));
        if (plan) {
          plan->count = holdersBefore;
          for (unsigned i = first; i < data.orgCount; ++i) {
            plan->pots[i] = {};
            data.finance[i] = {};
            for (unsigned j = 0; j < previous[chain].orgCount; ++j)
              if (!strcmp(data.orgs[i].id, previous[chain].orgs[j].id)) data.finance[i] = previous[chain].finance[j];
          }
        }
      }
    }
    if (reviewed && !readReview(reply, sample, data, reviewed, details, symbols)) LOG_ERR(kTag, "Review queue unavailable");
    if (!file.close() || reply.ioFailed()) {
      details.ok = false;
      if (plan) plan->count = 0;
      data.finance = previous[chain].finance;
      // A failed read cannot remap old finance records to newly sorted orgs.
      for (unsigned i = 0; i < data.orgCount; ++i)
        if (i >= previous[chain].orgCount || strcmp(data.orgs[i].id, previous[chain].orgs[i].id)) data.finance[i] = {};
      if (disproven) data.finance[0].stamps[OrgFinance::Shares] = {};
    }
    if (slots[chain] >= 0 && details.ok && !cancelled.load()) {
      details.ok = carryDetails(slots[chain], previous[chain], data, details);
    }
    const bool synced = details.ok && details.file.sync();
    const bool detailClosed = details.file && details.file.close();
    if (synced && detailClosed)
      staged |= 1 << chain;
    else
      LOG_ERR(kTag, "Could not stage dashboard details for chain %u", unsigned(chain));
    if constexpr (DetailedTrace) {
      for (unsigned i = 0; i < data.orgCount; ++i) {
        const auto& org = data.orgs[i];
        LOG_INF(kTag, "Org %u/%u %s: votes=%u review=%u tasks=%u ballots=%u", unsigned(chain), i, org.name,
                unsigned(org.openCount & 0x7f), reviewCount(org), unsigned(org.taskCount),
                unsigned(org.ballotItems));
      }
    }
  }
  return cancelled.load() ? 0 : updated;
}

// Up to four distinct holders per batch, regardless of which orgs use them.
// At most 20 reads plus a chain check, with one outstanding TLS client.
constexpr unsigned kRpcHolders = 4;

void addressHex(char* out, const Address& bytes) {
  constexpr char letters[] = "0123456789abcdef";
  for (auto byte : bytes) {
    *out++ = letters[byte >> 4];
    *out++ = letters[byte & 15];
  }
  *out = 0;
}

const PayoutToken* balanceToken(Chain chain, unsigned asset) {
  return chain == Arbitrum ? &kTokens[asset] : asset < 4 ? &kTokens[asset + 2] : nullptr;
}

int makeBalanceRequest(Chain chain, const FinancePlan& plan, unsigned start, unsigned calls, Request& request) {
  auto* buffer = request.data();
  const unsigned assets = chain == Arbitrum ? 2 : 5;
  int used = sprintf(buffer, "[{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"eth_chainId\",\"params\":[]}");
  for (unsigned i = 0; i < calls; ++i) {
    char holder[41], asset[41], args[147];
    addressHex(holder, plan.holders[start + i / assets]);
    const auto* token = balanceToken(chain, i % assets);
    if (token) {
      addressHex(asset, token->address);
      snprintf(args, sizeof(args), "{\"to\":\"0x%s\",\"data\":\"0x70a08231000000000000000000000000%s\"}", asset,
               holder);
    } else {
      snprintf(args, sizeof(args), "\"0x%s\"", holder);
    }
    const size_t room = request.size() - used;
    const int length = snprintf(buffer + used, room,
                                ",{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"%s\",\"params\":[%s,"
                                "{\"blockHash\":\"%s\",\"requireCanonical\":true}]}",
                                i + 1, token ? "eth_call" : "eth_getBalance", args, plan.hash);
    if (length < 0 || size_t(length + 1) >= room) return 0;
    used += length;
  }
  buffer[used++] = ']';
  buffer[used] = 0;
  return used;
}

bool addHexBalance(NativeSum& total, std::string_view hex, const PayoutToken* token) {
  if (hex.size() < 3 || hex.size() > 66 || hex.substr(0, 2) != "0x" ||
      (token ? hex.size() != 66 : hex.size() > 3 && hex[2] == '0'))
    return false;
  const bool micro = token && token->decimals == 6;
  NativeSum parsed;
  for (const auto c : hex.substr(2)) {
    const int digit = hexDigit(c);
    if (digit < 0) return false;
    const uint64_t next = uint64_t(parsed.remainder) * 16 + digit;
    const unsigned carry = micro ? digit : next / NanoScale;
    if (parsed.nano > UINT64_MAX / 16) return false;
    parsed.nano = parsed.nano * 16 + carry;
    if (!micro) parsed.remainder = next % NanoScale;
  }
  if (micro) {
    if (parsed.nano > UINT64_MAX / 1000) return false;
    parsed.nano *= 1000;
  }
  return total.combine(parsed);
}

[[gnu::noinline]] bool readBalances(Chain chain, HalFile& file, unsigned calls, NativeSum* sums) {
  JsonInput input(file);
  const auto end = file.fileSize();
  const unsigned assets = chain == Arbitrum ? 2 : 5;
  uint32_t seen = 0;
  if (!input.take('[')) return false;
  do {
    const auto row = input.value();
    int id = -1;
    bool version = false;
    char result[66];
    unsigned length = 0;
    if (row.end - row.start > 256 ||
        !input.fields(row,
                      [&](std::string_view key, Span field) {
                        input.seek(field.start, field.end);
                        const unsigned width = field.end - field.start;
                        if (key == "id" && id < 0 && (width == 1 || width == 2)) {
                          id = input.read() - '0';
                          if (id < (width == 2) || id > 9) return false;
                          if (width == 2) {
                            const int digit = input.read() - '0';
                            if (digit < 0 || digit > 9) return false;
                            id = id * 10 + digit;
                          }
                          return true;
                        }
                        if (key == "jsonrpc" && !version && width == 5) {
                          for (const char c : std::string_view("\"2.0\""))
                            if (input.read() != c) return false;
                          version = true;
                          return true;
                        }
                        if (key != "result" || length || width < 5 || width > sizeof(result) + 2 || !input.take('"'))
                          return false;
                        length = width - 2;
                        for (unsigned i = 0; i < length; ++i) result[i] = input.read();
                        return input.read() == '"';
                      }) ||
        !version || !length || id < 0 || unsigned(id) > calls || (seen & (1U << id)))
      return false;
    seen |= 1U << id;
    const std::string_view value(result, length);
    if (id == 0 ? value != (chain == Arbitrum ? "0xa4b1" : "0x64")
                : !addHexBalance(sums[(id - 1) / assets], value, balanceToken(chain, (id - 1) % assets)))
      return false;
    input.seek(row.end, end);
  } while (input.take(','));
  return input.take(']') && input.space() < 0 && !input.ioFailed() && seen == (1U << (calls + 1)) - 1;
}

[[gnu::noinline]] bool fetchBalances(Chain chain, const FinancePlan& plan, ChainData& data, Request& request,
                                     const std::atomic<bool>& cancelled) {
  NativeSum sums[OrgLimit * 2]{};
  const auto* path = kSpool[chain];  // The graph body has already been consumed and closed.
  const unsigned assets = chain == Arbitrum ? 2 : 5;
  for (unsigned start = 0; start < plan.count; start += kRpcHolders) {
    if (cancelled.load()) return false;
    const unsigned calls = std::min<unsigned>(kRpcHolders, plan.count - start) * assets;
    const int length = makeBalanceRequest(chain, plan, start, calls, request);
    if (!length) return false;
    auto spool = Storage.open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (!spool) return false;
    const auto size = post(kRpcEndpoints[chain], chain, request.data(), length, spool, cancelled, 8192);
    if (!spool.close() || !size) return false;
    spool = Storage.open(path, O_RDONLY);
    if (!spool) return false;
    const bool valid = spool.fileSize() == size && readBalances(chain, spool, calls, sums + start);
    if (!spool.close() || !valid) return false;
  }
  for (unsigned i = 0; i < data.orgCount; ++i) {
    const auto [executor, pool] = plan.pots[i];
    if (!executor || !pool) continue;
    auto total = sums[executor - 1];
    if (executor != pool && !total.combine(sums[pool - 1])) continue;
    auto& finance = data.finance[i];
    finance.nano[OrgFinance::Executor] = sums[executor - 1].displayNano();
    finance.nano[OrgFinance::BountyPool] = sums[pool - 1].displayNano();
    finance.nano[OrgFinance::Held] = total.displayNano();
    finance.stamps[OrgFinance::Pots] = {data.protocol.indexedAt, data.protocol.block};
    finance.aliased = executor == pool;
  }
  return true;
}

}  // namespace

uint8_t refresh(std::unique_ptr<Dashboard>& incoming, const Dashboard& previous,
                const std::array<int8_t, ChainCount>& slots, uint8_t& staged, const std::atomic<bool>& cancelled) {
  staged = 0;
#ifdef SIMULATOR
  const bool clockSynced = true;
#else
  const bool clockSynced = !cancelled.load() && trustedtime::syncNow(2500);
#endif
  if (cancelled.load()) return 0;
  if (!Storage.exists("/.crosspoint") && !Storage.mkdir("/.crosspoint")) {
    LOG_ERR(kTag, "Cannot create dashboard cache directory");
    return 0;
  }
  struct Spools {
    std::array<size_t, ChainCount> sizes{};
    ~Spools() {
      for (const auto path : kSpool) {
        if (Storage.exists(path)) Storage.remove(path);
      }
    }
  } spools;

  const int64_t now = clockSynced ? std::time(nullptr) : 0;
  Since since{};
  fetchBodies(previous, now, since, spools.sizes, cancelled);
  if (cancelled.load() || (!spools.sizes[Arbitrum] && !spools.sizes[Gnosis])) return 0;
  const auto plans = makeUniqueNoThrow<FinancePlan[]>(ChainCount);
  if (!plans) LOG_ERR(kTag, "Cannot allocate finance read plan");
  const auto updated = parseBodies(incoming, previous, slots, now, since, spools.sizes, plans.get(), staged, cancelled);
  if (plans && (plans[Arbitrum].count || plans[Gnosis].count) && updated && !cancelled.load()) {
    // The graph's JSON budget and detail scratch are freed before reopening TLS.
    const auto request = makeUniqueNoThrow<Request>();
    for (const auto chain : {Arbitrum, Gnosis}) {
      if (plans[chain].count &&
          (!request || !fetchBalances(chain, plans[chain], (*incoming)[chain], *request, cancelled)))
        LOG_ERR(kTag, "Treasury balances unavailable on chain %u", unsigned(chain));
    }
  }
  return cancelled.load() ? 0 : updated;
}

}  // namespace poa_stats
