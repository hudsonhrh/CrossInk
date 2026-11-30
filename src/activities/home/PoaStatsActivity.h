#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <memory>

#include "activities/Activity.h"
#include "activities/ScreenTransitionRefresh.h"
#include "network/PoaStats.h"

class PoaStatsActivity final : public Activity {
 public:
  PoaStatsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return phase != Phase::Idle; }
  bool allowFrontlightPanelGesture() const override { return phase == Phase::Idle; }
  bool allowGlobalHomeSwipeGesture() const override { return false; }
  bool handleHomeGesture() override;

 private:
  enum class Phase : uint8_t { Idle, Wifi, Fetching, Cancelling };
  enum class Status : uint8_t { Cached, Refreshed, Failed };
  enum class Page : uint8_t {
    Overview,
    Protocol,
    Profile,
    Organizations,
    Tasks,
    Ballots,
    Org,
    Task,
    Ballot,
    Vote,
    About,
    Finance,
    Review,
    ReviewTask
  };

  struct Item {
    poa_stats::Chain chain = poa_stats::Arbitrum;
    uint8_t org = 0;
    uint8_t entry = 0;
    uint8_t reviewRow = 0;
  };

  struct View {
    Page page = Page::Overview;
    uint8_t focus = 0;
    uint8_t sheet = 0;
    Item item{};
    bool hasAbout = false;
  };

  struct Layout;
  Layout layout() const;
  uint32_t coverageBaseline(poa_stats::Chain chain) const;
  const View& view() const { return views[depth]; }
  std::size_t itemCount(Page page) const;
  Item itemAt(Page page, std::size_t index) const;
  uint8_t selectableCount(const Layout& layout) const;
  uint8_t sheetCount(const Layout& layout) const;
  void activate(unsigned index);
  void open(Page page, Item item);
  void moveFocus(int delta, int count);
  void moveSheet(int delta);
  bool readingDetail() const {
    return (view().page >= Page::Task && view().page <= Page::About) || view().page == Page::ReviewTask;
  }
  void loadPageDetail();
  int detailHeader(const Layout& layout, bool draw, bool first) const;
  void drawDescription(const Layout& layout, int y) const;
  void goBack();

  void startRefresh();
  void startWorker();
  static void workerEntry(void* context);
  void collectRefresh();
  void releaseWifi();
  void releaseWorker();

  poa_stats::Dashboard cached{};
  std::unique_ptr<poa_stats::Dashboard> incoming;
  std::array<Status, poa_stats::ChainCount> status{};
  std::array<bool, poa_stats::ChainCount> persisted{};
  std::array<uint32_t, poa_stats::ChainCount> sequence{};
  std::array<int8_t, poa_stats::ChainCount> slot{};
  std::atomic<bool> cancelled{false};
  std::atomic<bool> done{false};
  uint8_t updatedChains = 0;
  uint8_t staged = 0;
  TaskHandle_t worker = nullptr;
  Phase phase = Phase::Idle;
  bool ownsWifi = false;
  bool cacheWriteFailed = false;
  std::array<View, 6> views{};
  std::unique_ptr<poa_stats::Detail> detail;
  // Only the selected organization's list is loaded from SD.
  struct ReviewRow {
    char title[sizeof(poa_stats::Task::title)];
    uint8_t ordinal;
  };
  ReviewRow reviewRows[poa_stats::ReviewItemLimit]{};
  uint8_t reviewLoaded = 0;
  bool reviewNeedsRefresh() const;
  std::array<poa_stats::DetailIndex, poa_stats::ChainCount> detailIndex{};
  std::array<uint16_t, 96> detailOffsets{};
  uint32_t detailNow = 0;  // Keep detail pagination stable while it is open.
  uint8_t detailPages = 1;
  uint8_t depth = 0;
  ScreenTransitionRefresh transitionRefresh;
};
