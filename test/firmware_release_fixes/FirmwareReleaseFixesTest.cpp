#include <AtomicFile.h>
#include <HalStorage.h>

#include <cassert>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "lib/JsonParser/ReleaseJsonParser.h"
#include "src/network/OtaUpdater.h"

#define LOG_ERR(...) ((void)0)
#define LOG_DBG(...) ((void)0)
#define tr(id) #id

struct RenderLock {
  static inline std::mutex mutex;
  static inline thread_local bool owned = false;
  std::lock_guard<std::mutex> lock{mutex};
  template <typename... T>
  explicit RenderLock(T&...) {
    owned = true;
  }
  ~RenderLock() { owned = false; }
};

void delay(unsigned long) {}
unsigned long millis() { return 1; }

struct Rect {
  int x = 0, y = 0, width = 0, height = 0;
};
struct ThemeMetrics {
  int contentSidePadding = 12, verticalSpacing = 6, progressBarHeight = 12;
};
struct Frame {
  int percent = -1;
  std::vector<std::string> lines;
};
struct GfxRenderer {
  uint32_t page = 0;
  bool fadingFix = false;
  std::vector<Frame> drawn;
  Frame current;
  void clearScreen() {}
  void setFadingFix(bool enabled) {
    assert(RenderLock::owned);
    fadingFix = enabled;
  }
  void displayBuffer() {
    assert(RenderLock::owned);
    drawn.push_back(current);
    current = {};
  }
};

namespace FsHelpers {
bool hasEpubExtension(const std::string& path) { return path.ends_with(".epub"); }
bool hasXtcExtension(const std::string& path) { return path.ends_with(".xtc"); }
bool hasTxtExtension(const std::string& path) { return path.ends_with(".txt"); }
bool hasMarkdownExtension(const std::string& path) { return path.ends_with(".md"); }
}  // namespace FsHelpers

const char BOOK[] = "/book.epub";
const char PROGRESS[] = "/annotations/progress";
const char BOOKMARKS[] = "/annotations/bookmarks";
const char CLIPPINGS_PATH[] = "/annotations/clippings";
bool failCleanup;
unsigned syncRemovals, invalidations, metadataRemovals;
void removeMetadata(const char* path, const std::string& book) {
  assert(!Storage.exists(book.c_str()));
  ++metadataRemovals;
  Storage.remove(path);
}
struct Epub {
  std::string path;
  Epub(const std::string& p, const char*) : path(p) {}
  bool clearCache() {
    assert(!Storage.exists(path.c_str()));
    if (failCleanup) return false;
    removeMetadata(PROGRESS, path);
    return true;
  }
};
struct BookmarkStore {
  static void deleteForFilePath(const std::string& path, const char*) { removeMetadata(BOOKMARKS, path); }
};
struct ClippingStore {
  static void deleteForFilePath(const std::string& path, const char*) { removeMetadata(CLIPPINGS_PATH, path); }
};
namespace BookActions {
void clearFileMetadata(const std::string&);
std::vector<std::string> toasts;
void drawToast(const GfxRenderer&, const char* text) {
  assert(RenderLock::owned);
  toasts.emplace_back(text);
}
}  // namespace BookActions
namespace library {
void invalidateLibraryIndex() { ++invalidations; }
}  // namespace library
struct SyncPending {
  static constexpr int STATS_BIT = 1;
  unsigned marks = 0;
  static void removePath(const std::string&) { ++syncRemovals; }
  void mark(const std::string&, int bit) {
    assert(bit == STATS_BIT);
    ++marks;
  }
};
struct BookSyncFile {
  static void onDeleted(const std::string&) { ++syncRemovals; }
};
struct ImageFolderIndex {
  static void invalidateForPath(const char*) {}
};
struct {
  void markRegistryDirtyForPath(const char*) {}
} sdFontSystem;
bool isPinnedSleepFavorite(const std::string&) { return false; }
bool isPinnedBootFavorite(const std::string&) { return false; }
void unpinSleepFavorite() {}
void unpinBootFavorite() {}
struct {
  void removeByPath(const std::string&) {}
} RECENT_BOOKS;

enum class StrId { STR_DELETE_FILE_FAILED, STR_UPDATE_FAILED };
struct ActivityResult {
  bool isCancelled;
};
struct ConfirmationActivity {
  template <typename... T>
  explicit ConfirmationActivity(T&&...) {}
};
template <typename T, typename... Args>
auto makeUniqueNoThrow(Args&&... args) {
  return std::make_unique<T>(std::forward<Args>(args)...);
}
struct RecentBook {
  std::string path, title;
};
struct DeletionActivity {
  GfxRenderer renderer;
  int mappedInput = 0;
  std::function<void(const ActivityResult&)> result;
  unsigned reloads = 0, updates = 0;
  void requestUpdate(bool = false) { ++updates; }
};
struct LibraryActivity : DeletionActivity {
  std::optional<StrId> actionFeedback;
  unsigned long actionFeedbackShowTime = 0;
  bool scanCancelledThisVisit = false;
  void promptDeleteBook(const RecentBook&);
  void openDialog(std::unique_ptr<ConfirmationActivity>, std::function<void(const ActivityResult&)> cb) {
    result = [cb = std::move(cb)](const ActivityResult& res) {
      RenderLock lock;
      cb(res);
    };
  }
  void reloadAfterBookAction() { ++reloads; }
};
struct FileBrowserActivity : DeletionActivity {
  size_t selectorIndex = 1;
  void promptDeleteFile(const std::string&, const std::string&);
  void startActivityForResult(std::unique_ptr<ConfirmationActivity>, std::function<void(const ActivityResult&)> cb) {
    result = std::move(cb);
  }
  void loadFilesLocked() { ++reloads; }
  size_t entryCount() { return 0; }
};

namespace xtc {
struct PageInfo {
  uint16_t width = 24, height = 32;
};
enum class XtcError { OK };
}  // namespace xtc
struct Xtc {
  std::string cachePath, path;
  Xtc(std::string p, const std::string& cache) : cachePath(cache + "/xtc"), path(std::move(p)) {}
  const std::string& getPath() const { return path; }
  bool readProgress(const char*, uint32_t&) const;
  bool writeProgress(uint32_t) const;
  bool load() const { return true; }
  uint32_t getPageCount() const { return 100; }
  uint8_t getBitDepth() const { return 2; }
  bool getPageInfo(uint32_t page, xtc::PageInfo&) const { return page < getPageCount(); }
};
enum class XtchRenderPass { Base };
bool streamXtchRenderPass(const Xtc&, uint32_t page, uint16_t, uint16_t, GfxRenderer& renderer, XtchRenderPass) {
  renderer.page = page;
  return true;
}
xtc::XtcError drawXtgPageToBuffer(const Xtc&, uint32_t, const xtc::PageInfo&, GfxRenderer&) {
  return xtc::XtcError::OK;
}
struct XtcReaderActivity {
  std::unique_ptr<Xtc> xtc = std::make_unique<Xtc>("/book.xtc", "/.crosspoint");
  struct {
    uint32_t persisted = 0;
    void markPersisted(uint32_t page) { persisted = page; }
  } progressSaveDebouncer;
  SyncPending pendingSync;
  bool statsTrackingActive = true;
  uint32_t currentPage = 0;
  bool saveProgress(uint32_t);
  void loadProgress();
  static bool drawCurrentPageToBuffer(const std::string&, GfxRenderer&);
};

struct Clipping {
  uint16_t spineIndex = 3, startPage = 7, pageCount = 20, paragraphIndex = 11;
};
struct ClippingJumpResult {
  uint16_t spine, page, pages, paragraph, index;
};
struct {
  Clipping clipping;
  bool failRead = true;
  unsigned reads = 0;
  size_t clippingCount() const { return 3; }
  const Clipping* clippingAt(size_t index) const { return index < clippingCount() ? &clipping : nullptr; }
  bool readClippingText(size_t index, std::string& out) {
    assert(RenderLock::owned && index == 1);
    ++reads;
    out = failRead ? "partial" : "First paragraph.\n\nSecond paragraph.";
    return !failRead;
  }
} CLIPPINGS;
namespace clippingDetail {
void normalizeInPlace(std::string&) {}
}  // namespace clippingDetail
struct Actions {
  int count;
};
Actions touchDetailActions(const Rect&, const ThemeMetrics&, bool failed) { return {failed ? 2 : 1}; }
namespace TouchActionButtons {
int indexAt(Actions actions, int x, int) { return x >= 0 && x < actions.count ? x : -1; }
}  // namespace TouchActionButtons
struct EpubReaderClippingListActivity {
  struct {
    bool wasScreenTapped(int&, int&) const { return true; }
  } mappedInput;
  int selectedIndex = 1, detailPage = 0, detailLayoutWidth = 0, detailLinesPerPage = 0;
  bool detailMode = false, detailReadFailed = false, finished = false;
  std::string detailText;
  ClippingJumpResult result{};
  void rebuildDetailLayoutIfNeeded() {}
  void requestUpdate() {}
  void setResult(ClippingJumpResult value) { result = value; }
  void finish() { finished = true; }
  void openSelectedDetail();
  void jumpToSelectedClipping();
  void confirm();
  void tapAction(int);
};

constexpr int UI_10_FONT_ID = 0;
namespace UITheme {
void drawCenteredText(GfxRenderer& renderer, Rect, int, int, const char* text) {
  renderer.current.lines.emplace_back(text);
}
}  // namespace UITheme
struct {
  void drawProgressBar(GfxRenderer& renderer, Rect, int value, int total) {
    assert(total == 100);
    renderer.current.percent = value;
  }
} GUI;
enum class RequestUpdateResult { Rendered };
struct OtaUpdateActivity {
  enum State { UPDATE_IN_PROGRESS, FAILED } state = FAILED;
  StrId failureMessage = StrId::STR_UPDATE_FAILED;
  GfxRenderer renderer;
  OtaUpdater updater;
  OtaUpdater::Progress progress;
  int lastProgressStep = -2;
  void renderProgress();
  void runUpdateInstall();
  RequestUpdateResult requestUpdateAndWait() {
    RenderLock lock;
    renderProgress();
    return RequestUpdateResult::Rendered;
  }
  void requestUpdate(bool immediate) {
    assert(immediate);
    requestUpdateAndWait();
  }
};
std::string manifest;
OtaUpdater::OtaUpdaterError OtaUpdater::checkForUpdate() {
  ReleaseJsonParser parser;
  for (const char c : manifest) parser.feed(&c, 1);
  assert(parser.foundFirmware() && parser.foundTag());
  otaSize = parser.getFirmwareSize();
  return OK;
}
OtaUpdater::OtaUpdaterError OtaUpdater::installUpdate(ProgressCallback report, void* context, std::atomic<bool>*) {
  for (const auto [done, all] : {Progress{1, 0}, Progress{1, 200}, Progress{40, 200}, Progress{100, 200},
                                 Progress{150, 200}, Progress{200, 200}}) {
    if (otaSize && !all) continue;
    processedSize = done;
    totalSize = all;
    report(context);
  }
  return OK;
}
struct CrossPointSettings {
  uint8_t fadingFix = 0;
  static inline bool supported = true;
  static bool fadingFixSupported() { return supported; }
} SETTINGS;
struct SettingInfo {
  uint8_t CrossPointSettings::* valuePtr;
};
struct ActivityManager {
  GfxRenderer renderer;
  void setFadingFix(bool enabled);
};
struct SettingsActivity {
  GfxRenderer renderer;
  void toggleFadingFix();
};

#define CROSSINK_APP_PREPARE_UPLOADED_EPUB 1
struct PreparationServer {
  bool active = true, cancelled = false;
  bool cancelPreparationForExit() {
    cancelled = true;
    return active;
  }
  void servicePreparation() {}
  bool isPreparing() const { return active; }
};
struct {
  std::string openEpubPath;
} APP_STATE;
struct {
  void goToReader(const std::string&, bool) { assert(false); }
} activityManager;
void silentRestart() { assert(false); }
void silentRestartToReader() { assert(false); }
struct MappedInputManager {
  enum class Button { Back };
  bool back = true;
  bool wasPressed(Button) const { return back; }
};
namespace TouchHeaderBackButton {
bool wasTapped(MappedInputManager&, GfxRenderer&) { return false; }
}  // namespace TouchHeaderBackButton
struct CrossPointWebServerActivity {
  std::unique_ptr<PreparationServer> webServer = std::make_unique<PreparationServer>();
  bool leaveRequested = false, networkBootReady = false, finished = false;
  std::string returnBookPath;
  unsigned updates = 0;
  void updatePreparationDisplay() { ++updates; }
  void onGoHome() { finished = true; }
  void exitToOrigin();
};
struct CalibreConnectActivity {
  std::unique_ptr<PreparationServer> webServer = std::make_unique<PreparationServer>();
  MappedInputManager mappedInput;
  GfxRenderer renderer;
  bool preparing = true, exitRequested = false, finished = false;
  unsigned updates = 0;
  void updatePreparationDisplay() { ++updates; }
  void finish() { finished = true; }
  void loop();
};

#include "Production.inc"

void deletion() {
  for (const bool library : {false, true}) {
    for (const bool sourceFails : {true, false}) {
      fake::reset();
      fake::add(BOOK);
      for (const auto* path : {PROGRESS, BOOKMARKS, CLIPPINGS_PATH}) fake::add(path);
      syncRemovals = invalidations = metadataRemovals = 0;
      BookActions::toasts.clear();
      failCleanup = !sourceFails;  // A cleanup failure cannot reclassify a removed book.
      if (sourceFails) fake::failRemovePath = BOOK;
      if (library) {
        LibraryActivity activity;
        activity.promptDeleteBook({BOOK, "Book"});
        activity.result({false});
        assert(activity.actionFeedback.has_value() == sourceFails);
        if (sourceFails) assert(*activity.actionFeedback == StrId::STR_DELETE_FILE_FAILED);
        assert(activity.reloads == !sourceFails);
      } else {
        FileBrowserActivity activity;
        activity.promptDeleteFile(BOOK, "Book");
        activity.result({false});
        assert(BookActions::toasts.size() == sourceFails);
        if (sourceFails) assert(BookActions::toasts.front() == "STR_DELETE_FILE_FAILED");
        assert(activity.reloads == !sourceFails);
      }
      assert(Storage.exists(BOOK) == sourceFails);
      assert(Storage.exists(PROGRESS));  // source or cache removal failed
      assert(Storage.exists(BOOKMARKS) == sourceFails);
      assert(Storage.exists(CLIPPINGS_PATH) == sourceFails);
      assert(metadataRemovals == (sourceFails ? 0u : 2u));
      assert(syncRemovals == (sourceFails ? 0u : 2u));
      assert(invalidations == !sourceFails);
    }
  }
}

void xtcProgress() {
  const std::string path = "/.crosspoint/xtc/progress.bin";
  fake::reset();
  fake::add(path, std::string("\x29\0\0\0", 4));  // legacy page 41
  XtcReaderActivity reader;
  GfxRenderer display;
  reader.loadProgress();
  assert(reader.currentPage == 41);
  assert(XtcReaderActivity::drawCurrentPageToBuffer("/book.xtc", display) && display.page == 41);

  for (auto fault : {&fake::failWritePath, &fake::failSyncPath, &fake::failClosePath, &fake::failRenameToPath}) {
    *fault = fault == &fake::failRenameToPath ? path : path + ".tmp";
    assert(!reader.saveProgress(55));
    assert(reader.progressSaveDebouncer.persisted == 0 && reader.pendingSync.marks == 0);
    assert(XtcReaderActivity::drawCurrentPageToBuffer("/book.xtc", display) && display.page == 41);
  }
  for (const bool withPrimary : {true, false}) {
    assert(Storage.rename(path.c_str(), (path + ".bak").c_str()));
    if (withPrimary) fake::add(path, std::string("\x37\0\0\0", 4));
    assert(XtcReaderActivity::drawCurrentPageToBuffer("/book.xtc", display) && display.page == 41);
    reader.loadProgress();
    assert(reader.currentPage == 41 && !Storage.exists((path + ".bak").c_str()));
  }
  fake::failClosePath = path;
  uint32_t page = 99;
  assert(!reader.xtc->readProgress("XTR", page) && page == 99);
  assert(reader.saveProgress(55));
  assert(reader.progressSaveDebouncer.persisted == 55 && reader.pendingSync.marks == 1);
  XtcReaderActivity reopened;
  reopened.loadProgress();
  assert(reopened.currentPage == 55);
  assert(XtcReaderActivity::drawCurrentPageToBuffer("/book.xtc", display) && display.page == 55);
}

void clippingRetry() {
  for (const bool touch : {false, true}) {
    EpubReaderClippingListActivity activity;
    CLIPPINGS.reads = 0;
    CLIPPINGS.failRead = true;
    activity.openSelectedDetail();
    assert(activity.detailMode && activity.detailReadFailed && activity.detailText.empty());
    CLIPPINGS.failRead = false;
    if (touch)
      activity.tapAction(0);
    else
      activity.confirm();
    assert(CLIPPINGS.reads == 2 && !activity.detailReadFailed && activity.selectedIndex == 1);
    assert(activity.detailText == "First paragraph.\n\nSecond paragraph.");
    assert(!activity.finished);
    if (touch)
      activity.tapAction(0);
    else
      activity.confirm();
    assert(activity.finished && activity.result.index == 1 && activity.result.paragraph == 11);
  }
  EpubReaderClippingListActivity failed;
  CLIPPINGS.failRead = true;
  failed.openSelectedDetail();
  failed.tapAction(1);
  assert(failed.finished && failed.result.spine == 3 && failed.result.page == 7);
}

void otaProgress() {
  for (const std::string sizeField : {"", R"(,"size":0)", R"(,"size":100)"}) {
    manifest = R"({"tag_name":"v9.0","assets":[{"name":"firmware.bin","browser_download_url":"https://device/fw")" +
               sizeField + "}]}";
    OtaUpdateActivity activity;
    assert(activity.updater.checkForUpdate() == OtaUpdater::OK);
    activity.runUpdateInstall();
    const auto& frames = activity.renderer.drawn;
    assert(frames.size() == (activity.updater.getOtaSize() ? 5 : 6));
    assert(frames.front().lines.front() == "STR_UPDATING");
    if (activity.updater.getOtaSize()) {
      assert(frames.front().percent == 0 && frames.front().lines.back() == "0 / 200");
    } else {
      assert(frames.front().percent == -1 && frames.front().lines.size() == 1);
      assert(frames[1].percent == 0 && frames[1].lines.back() == "1 / 200");
    }
    assert(frames[frames.size() - 3].percent == 50 && frames[frames.size() - 3].lines.back() == "100 / 200");
    assert(frames[frames.size() - 2].percent == 75 && frames[frames.size() - 2].lines.back() == "150 / 200");
    assert(frames.back().percent == 100 && frames.back().lines.back() == "200 / 200");
  }
}

void fadingFix() {
  SettingsActivity device;
  device.toggleFadingFix();
  assert(SETTINGS.fadingFix == 1 && device.renderer.fadingFix);
  device.toggleFadingFix();
  assert(SETTINGS.fadingFix == 0 && !device.renderer.fadingFix);
  ActivityManager web;
  web.setFadingFix(true);
  assert(web.renderer.fadingFix);
  web.setFadingFix(false);
  assert(!web.renderer.fadingFix);
  CrossPointSettings::supported = false;
  web.setFadingFix(true);
  assert(!web.renderer.fadingFix);
}

void backDuringPreparation() {
  CrossPointWebServerActivity transfer;
  transfer.exitToOrigin();
  assert(transfer.leaveRequested && transfer.webServer->cancelled && transfer.updates == 1 && !transfer.finished);
  transfer.webServer->active = false;
  transfer.exitToOrigin();
  assert(transfer.finished);

  CalibreConnectActivity calibre;
  calibre.loop();
  assert(calibre.exitRequested && calibre.webServer->cancelled && calibre.updates == 1 && !calibre.finished);
  calibre.mappedInput.back = false;
  calibre.webServer->active = false;
  calibre.loop();
  assert(calibre.finished);
}

int main() {
  deletion();
  xtcProgress();
  clippingRetry();
  otaProgress();
  fadingFix();
  backDuringPreparation();
}
