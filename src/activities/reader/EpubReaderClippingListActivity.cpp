#include "EpubReaderClippingListActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include <algorithm>
#include <cstdio>

#include "FilenameFontSystem.h"
#include "MappedInputManager.h"
#include "ReaderUtils.h"
#include "activities/ActivityResult.h"
#include "activities/home/FileBrowserActionActivity.h"
#include "components/TouchActionButtons.h"
#include "components/TouchHeaderBackButton.h"
#include "components/UITheme.h"
#include "components/UIThemeTokens.h"
#include "components/UiAppHelpers.h"
#include "fontIds.h"

namespace fui = freeink::ui;

namespace {
constexpr fui::ActionId ACTION_ROW = 1;
constexpr int DETAIL_START_Y = 70;
constexpr int DETAIL_SIDE_MARGIN = 20;
constexpr int DETAIL_BOTTOM_RESERVE = 55;
constexpr int DETAIL_LINE_GAP = 6;
constexpr int TOUCH_DETAIL_BUTTON_HEIGHT = 52;
constexpr int TOUCH_DETAIL_PAGE_LABEL_RESERVE = 24;
static_assert(CLIPPING_TEXT_MAX <= UINT16_MAX);

Rect clippingHeaderRect(const GfxRenderer& renderer, const Rect& safe, const MappedInputManager& mappedInput) {
  return TouchHeaderBackButton::headerRect(renderer, mappedInput, safe);
}

#if CROSSINK_APP_CAP_TOUCH
TouchActionButtons::Layout touchDetailActions(const Rect& safe, const ThemeMetrics& metrics, bool failed) {
  const int sidePadding = std::min(metrics.contentSidePadding, std::max(0, safe.width / 2 - 1));
  const int height = failed ? 2 * TOUCH_DETAIL_BUTTON_HEIGHT + metrics.verticalSpacing : TOUCH_DETAIL_BUTTON_HEIGHT;
  return TouchActionButtons::vertical(
      Rect{safe.x + sidePadding, safe.y + safe.height - metrics.verticalSpacing - height,
           std::max(1, safe.width - sidePadding * 2), height},
      failed ? 2 : 1, TOUCH_DETAIL_BUTTON_HEIGHT, metrics.verticalSpacing);
}
#endif
}  // namespace

EpubReaderClippingListActivity::EpubReaderClippingListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : Activity("EpubClippingList", renderer, mappedInput),
      uiTarget(makeUiTarget(renderer)),
      app(uiTarget, uiTarget.deviceContext()) {}

void EpubReaderClippingListActivity::onEnter() {
  Activity::onEnter();
  {
    RenderLock lock(*this);
    filenameFontSystem.ensureLoaded(renderer);
  }
  selectedIndex = 0;
  topIndex = 0;
  visibleRows = 1;
  uiReady = false;
  initialListRender = true;
  applySharedUiTheme(app, uiTarget);
  app.setScreen(&EpubReaderClippingListActivity::listScreen, this);
  detailText.reserve(CLIPPING_TEXT_MAX);
  detailLines.reserve(32);
  uiItems.resize(CLIPPINGS.clippingCount());
  previewWindow.invalidate();
  previewWindow.reserve(CLIPPINGS.clippingCount());
  requestUpdate();
}

int EpubReaderClippingListActivity::getDetailTextWidth() const {
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  return std::max(1, safe.width - DETAIL_SIDE_MARGIN * 2);
}

int EpubReaderClippingListActivity::getDetailLinesPerPage() const {
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int lineStep = renderer.getLineHeight(renderer.filenameFontId(UI_10_FONT_ID)) + DETAIL_LINE_GAP;
#if CROSSINK_APP_CAP_TOUCH
  if (mappedInput.hasTouchHardware()) {
    const Rect header = clippingHeaderRect(renderer, safe, mappedInput);
    const auto actions = touchDetailActions(safe, metrics, detailReadFailed);
    const int textStart = header.y + header.height + metrics.verticalSpacing;
    const int textBottom = actions.container.y - metrics.verticalSpacing - TOUCH_DETAIL_PAGE_LABEL_RESERVE;
    return std::max(1, (textBottom - textStart) / std::max(1, lineStep));
  }
#endif
  const int available = safe.height - DETAIL_START_Y - DETAIL_BOTTOM_RESERVE;
  return std::max(1, available / std::max(1, lineStep));
}

int EpubReaderClippingListActivity::getDetailPageCount() const {
  if (detailLinesPerPage <= 0) return 1;
  return std::max(1, static_cast<int>((detailLines.size() + detailLinesPerPage - 1) / detailLinesPerPage));
}

void EpubReaderClippingListActivity::closeDetail() {
  RenderLock lock(*this);
  detailMode = false;
  detailPage = 0;
  detailText.clear();
  detailLines.clear();
  detailLayoutWidth = 0;
  detailLinesPerPage = 0;
  requestUpdate();
}

void EpubReaderClippingListActivity::jumpToSelectedClipping() {
  if (selectedIndex < 0 || selectedIndex >= static_cast<int>(CLIPPINGS.clippingCount())) return;

  const Clipping* clipping = CLIPPINGS.clippingAt(static_cast<size_t>(selectedIndex));
  if (!clipping) return;
  setResult(ClippingJumpResult{clipping->spineIndex, clipping->startPage, clipping->pageCount, clipping->paragraphIndex,
                               static_cast<uint16_t>(selectedIndex)});
  finish();
}

void EpubReaderClippingListActivity::openSelectedDetail() {
  // Serialize the detail read with the render task's batched store read.
  RenderLock lock(*this);
  if (selectedIndex < 0 || selectedIndex >= static_cast<int>(CLIPPINGS.clippingCount())) return;

  detailReadFailed = !CLIPPINGS.readClippingText(static_cast<size_t>(selectedIndex), detailText);
  if (detailReadFailed) {
    detailText.clear();
  } else {
    clippingDetail::normalizeInPlace(detailText);
  }
  detailPage = 0;
  detailLayoutWidth = 0;
  detailLinesPerPage = 0;
  rebuildDetailLayoutIfNeeded();
  detailMode = true;
  requestUpdate();
}

void EpubReaderClippingListActivity::rebuildDetailLayoutIfNeeded() {
  const int textWidth = getDetailTextWidth();
  const int linesPerPage = getDetailLinesPerPage();
  if (textWidth == detailLayoutWidth && linesPerPage == detailLinesPerPage && !detailLines.empty()) return;

  const int fontId = renderer.filenameFontId(UI_10_FONT_ID);
  clippingDetail::wrap(
      detailText, textWidth, [this, fontId](const char* text) { return renderer.getTextWidth(fontId, text); },
      detailLines);
  if (detailLines.empty()) detailLines.emplace_back(0, 0);
  detailLayoutWidth = textWidth;
  detailLinesPerPage = linesPerPage;
  detailPage = std::min(detailPage, getDetailPageCount() - 1);
}

void EpubReaderClippingListActivity::deleteSelectedClipping() {
  RenderLock lock(*this);
  if (selectedIndex < 0 || selectedIndex >= static_cast<int>(CLIPPINGS.clippingCount())) return;

  if (!CLIPPINGS.removeClippingAt(static_cast<size_t>(selectedIndex))) return;

  previewWindow.invalidate();
  detailMode = false;
  detailText.clear();
  detailLines.clear();
  detailLayoutWidth = 0;
  detailLinesPerPage = 0;
  if (CLIPPINGS.clippingCount() == 0) {
    selectedIndex = 0;
  } else if (selectedIndex >= static_cast<int>(CLIPPINGS.clippingCount())) {
    selectedIndex = static_cast<int>(CLIPPINGS.clippingCount()) - 1;
  }
  topIndex = followListSelection(selectedIndex, topIndex, visibleRows, static_cast<int>(CLIPPINGS.clippingCount()));
  uiItems.resize(CLIPPINGS.clippingCount());
  requestUpdate();
}

void EpubReaderClippingListActivity::showClippingActionMenu(const bool ignoreInitialConfirmRelease) {
  if (selectedIndex < 0 || selectedIndex >= static_cast<int>(CLIPPINGS.clippingCount())) return;

  const Clipping* selectedClipping = CLIPPINGS.clippingAt(static_cast<size_t>(selectedIndex));
  if (!selectedClipping) return;
  const char* title = selectedClipping->chapterTitle[0] != '\0' ? selectedClipping->chapterTitle : tr(STR_CLIPPINGS);
  const uint16_t selectedSpineIndex = selectedClipping->spineIndex;
  const uint16_t selectedStartPage = selectedClipping->startPage;
  const uint16_t selectedStartWordIndex = selectedClipping->startWordIndex;
  const uint32_t selectedTimestamp = selectedClipping->timestamp;
  std::vector<FileBrowserActionActivity::MenuItem> items;
  items.reserve(1);
  items.push_back({FileBrowserAction::Delete, StrId::STR_DELETE});

  startActivityForResult(
      std::make_unique<FileBrowserActionActivity>(renderer, mappedInput, title, std::move(items),
                                                  ignoreInitialConfirmRelease),
      [this, selectedSpineIndex, selectedStartPage, selectedStartWordIndex,
       selectedTimestamp](const ActivityResult& result) {
        longPressConfirmHandled = false;
        if (result.isCancelled) {
          requestUpdate();
          return;
        }

        const auto* actionResult = std::get_if<FileBrowserActionResult>(&result.data);
        if (!actionResult || static_cast<FileBrowserAction>(actionResult->action) != FileBrowserAction::Delete) {
          requestUpdate();
          return;
        }

        for (size_t i = 0; i < CLIPPINGS.clippingCount(); ++i) {
          const Clipping* clipping = CLIPPINGS.clippingAt(i);
          if (!clipping) continue;
          if (clipping->spineIndex == selectedSpineIndex && clipping->startPage == selectedStartPage &&
              clipping->startWordIndex == selectedStartWordIndex && clipping->timestamp == selectedTimestamp) {
            selectedIndex = static_cast<int>(i);
            deleteSelectedClipping();
            return;
          }
        }
        requestUpdate();
      });
}

void EpubReaderClippingListActivity::loop() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, detailMode);
  const Rect header = clippingHeaderRect(renderer, safe, mappedInput);
  if (TouchHeaderBackButton::wasTapped(mappedInput, header)) {
    if (detailMode) {
      closeDetail();
    } else {
      ActivityResult result;
      result.isCancelled = true;
      setResult(std::move(result));
      finish();
    }
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (detailMode) {
      closeDetail();
      return;
    }
    ActivityResult result;
    result.isCancelled = true;
    setResult(std::move(result));
    finish();
    return;
  }

  if (CLIPPINGS.clippingCount() > 0 && !longPressConfirmHandled &&
      mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      mappedInput.getHeldTime() >= ReaderUtils::DELETE_HOLD_MS) {
    longPressConfirmHandled = true;
    showClippingActionMenu(true);
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (longPressConfirmHandled) {
      longPressConfirmHandled = false;
      return;
    }
    if (CLIPPINGS.clippingCount() > 0 && selectedIndex >= 0 &&
        selectedIndex < static_cast<int>(CLIPPINGS.clippingCount())) {
      if (detailMode && !detailReadFailed) {
        jumpToSelectedClipping();
      } else {
        openSelectedDetail();
      }
    }
    return;
  }

  const int total = static_cast<int>(CLIPPINGS.clippingCount());
  if (total == 0) return;

  if (detailMode) {
    int touchX = 0;
    int touchY = 0;
    int detailTouchTop = safe.y + DETAIL_START_Y;
    int detailTouchBottom = safe.y + safe.height - DETAIL_BOTTOM_RESERVE;
#if CROSSINK_APP_CAP_TOUCH
    if (mappedInput.hasTouchHardware()) {
      const auto actions = touchDetailActions(safe, metrics, detailReadFailed);
      if (mappedInput.wasScreenTapped(touchX, touchY)) {
        const int action = TouchActionButtons::indexAt(actions, touchX, touchY);
        if (action >= 0) {
          if (detailReadFailed && action == 0) {
            openSelectedDetail();
          } else {
            jumpToSelectedClipping();
          }
          return;
        }
      }
      detailTouchTop = header.y + header.height + metrics.verticalSpacing;
      detailTouchBottom = actions.container.y;
    }
#endif
    if (!longPressConfirmHandled && mappedInput.isScreenTouchLongPress(touchX, touchY, ReaderUtils::DELETE_HOLD_MS) &&
        touchY >= detailTouchTop && touchY < detailTouchBottom) {
      mappedInput.suppressNextTouchTap();
      longPressConfirmHandled = true;
      showClippingActionMenu(false);
      return;
    }
    if (detailReadFailed) {
      buttonNavigator.onNextRelease([this] { jumpToSelectedClipping(); });
      return;
    }
    int detailPageCount;
    {
      RenderLock lock(*this);
      rebuildDetailLayoutIfNeeded();
      detailPageCount = getDetailPageCount();
    }
    const auto swipe = mappedInput.wasSwipe();
    if (swipe == MappedInputManager::SwipeDir::Up && detailPage < detailPageCount - 1) {
      detailPage++;
      requestUpdate();
      return;
    }
    if (swipe == MappedInputManager::SwipeDir::Down && detailPage > 0) {
      detailPage--;
      requestUpdate();
      return;
    }
    buttonNavigator.onNextRelease([this, detailPageCount] {
      if (detailPage < detailPageCount - 1) {
        detailPage++;
        requestUpdate();
      }
    });
    buttonNavigator.onPreviousRelease([this] {
      if (detailPage > 0) {
        detailPage--;
        requestUpdate();
      }
    });
    buttonNavigator.onNextContinuous([this, detailPageCount] {
      if (detailPage < detailPageCount - 1) {
        detailPage++;
        requestUpdate();
      }
    });
    buttonNavigator.onPreviousContinuous([this] {
      if (detailPage > 0) {
        detailPage--;
        requestUpdate();
      }
    });
    return;
  }

  const fui::InputSnapshot snap = touchSnapshotFrom(mappedInput);
  if (snap.touchPressed || snap.touchReleased) {
    fui::ActionEvent event;
    {
      RenderLock lock(*this);
      if (uiReady) {
        event = app.route(snap);
        if (event) app.clearTapFlash();
        if (app.invalidated()) requestUpdate();
      }
    }
    // Open the row from the input loop after routing releases the render lock.
    if (event.action == ACTION_ROW && event.value >= 0 && static_cast<size_t>(event.value) < CLIPPINGS.clippingCount()) {
      selectedIndex = event.value;
      if (event.longPress) {
        showClippingActionMenu(false);
      } else {
        openSelectedDetail();
      }
      return;
    }
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    const int next = scrollListBy(topIndex, swipe == MappedInputManager::SwipeDir::Up ? visibleRows : -visibleRows,
                                  visibleRows, total);
    if (next != topIndex) {
      topIndex = next;
      requestUpdate();
    } else if (swipe == MappedInputManager::SwipeDir::Down && topIndex == 0) {
      // Match the physical Previous button: the touch gesture for the previous
      // list page wraps from the first clipping to the last one.
      selectedIndex = total - 1;
      topIndex = followListSelection(selectedIndex, topIndex, visibleRows, total);
      requestUpdate();
    }
    return;
  }

  const auto moveSelection = [this, total](const int next) {
    selectedIndex = next;
    topIndex = followListSelection(selectedIndex, topIndex, visibleRows, total);
    requestUpdate();
  };
  buttonNavigator.onNextRelease(
      [this, total, &moveSelection] { moveSelection(ButtonNavigator::nextIndex(selectedIndex, total)); });
  buttonNavigator.onPreviousRelease(
      [this, total, &moveSelection] { moveSelection(ButtonNavigator::previousIndex(selectedIndex, total)); });
  buttonNavigator.onNextContinuous([this, total, &moveSelection] {
    moveSelection(ButtonNavigator::nextPageIndex(selectedIndex, total, visibleRows));
  });
  buttonNavigator.onPreviousContinuous([this, total, &moveSelection] {
    moveSelection(ButtonNavigator::previousPageIndex(selectedIndex, total, visibleRows));
  });
}

void EpubReaderClippingListActivity::listScreen(UiApp::ScreenType& screen, void* user) {
  static_cast<EpubReaderClippingListActivity*>(user)->buildListScreen(screen);
}

void EpubReaderClippingListActivity::buildListScreen(UiApp::ScreenType& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer);
  setUiContentMargin(screen, renderer,
                     fui::Insets{static_cast<int16_t>(TouchHeaderBackButton::contentTop(renderer, mappedInput, safe.y)),
                                 static_cast<int16_t>(renderer.getScreenWidth() - safe.x - safe.width),
                                 static_cast<int16_t>(renderer.getScreenHeight() - safe.y - safe.height),
                                 static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));
  const size_t count = CLIPPINGS.clippingCount();
  if (count == 0) {
    screen.centeredText(tr(STR_NO_CLIPPINGS), screen.theme().bodyText);
    return;
  }
  FilenameUiFontScope fonts(uiTarget, renderer);
  fui::ListProps props;
  props.action = ACTION_ROW;
  props.inputMask = static_cast<uint16_t>(fui::InputTouch | fui::InputLongPress);
  const fui::Rect bounds = screen.body();
  const auto rows = configureUiList(props, screen.theme(), bounds, UiListRowType::WithSubtitle);
  visibleRows = std::min(rows > 0 ? static_cast<int>(rows) : 1, static_cast<int>(ClippingPreviewWindow::CAPACITY));
  topIndex = scrollListBy(topIndex, 0, visibleRows, static_cast<int>(count));
  const int end = std::min({static_cast<int>(count), static_cast<int>(uiItems.size()), topIndex + visibleRows});
  const int drawCount = std::max(0, end - topIndex);
  previewWindow.load(CLIPPINGS, static_cast<size_t>(topIndex), static_cast<size_t>(drawCount));
  for (int i = topIndex; i < end; ++i) {
    const size_t slot = static_cast<size_t>(i - topIndex);
    const Clipping* clipping = CLIPPINGS.clippingAt(static_cast<size_t>(i));
    fui::ListItem& item = uiItems[static_cast<size_t>(i)];
    item = fui::ListItem{};
    item.label = previewWindow[slot].c_str();
    if (clipping) item.subtitle = clipping->chapterTitle[0] != '\0' ? clipping->chapterTitle : tr(STR_UNKNOWN_CHAPTER);
    item.actionValue = static_cast<int16_t>(i);
  }

  // Keep previews limited to the populated window while giving FreeInkUI the
  // full count so its scroll indicator reflects the whole clipping list.
  props.items = uiItems.data() + topIndex;
  props.itemsWindowFirst = static_cast<uint16_t>(topIndex);
  props.itemsWindowCount = static_cast<uint16_t>(drawCount);
  props.count = static_cast<uint16_t>(count);
  props.selectedIndex = static_cast<int16_t>(selectedIndex);
  props.topIndex = static_cast<uint16_t>(topIndex);
  screen.list(props);
}

void EpubReaderClippingListActivity::renderDetail() {
  rebuildDetailLayoutIfNeeded();

  // Front-button hints move to a different physical edge for each reader
  // orientation. Reserve that edge while displaying detail controls.
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int contentX = safe.x;
  const int contentWidth = safe.width;
  const int contentY = safe.y;
  const auto& metrics = UITheme::getInstance().getMetrics();

  const char* chapter = tr(STR_CLIPPINGS);
  const Clipping* selectedClipping =
      selectedIndex >= 0 ? CLIPPINGS.clippingAt(static_cast<size_t>(selectedIndex)) : nullptr;
  if (selectedClipping && selectedClipping->chapterTitle[0] != '\0') {
    chapter = selectedClipping->chapterTitle;
  }

  int textStartY = DETAIL_START_Y + contentY;
#if CROSSINK_APP_CAP_TOUCH
  const bool showTouchControls = mappedInput.hasTouchHardware();
  TouchActionButtons::Layout actions;
  if (showTouchControls) {
    const Rect header = clippingHeaderRect(renderer, safe, mappedInput);
    FilenameUiFontScope fonts(uiTarget, renderer);
    TouchHeaderBackButton::draw(renderer, uiTarget, header, chapter, true);
    textStartY = header.y + header.height + metrics.verticalSpacing;
    actions = touchDetailActions(safe, metrics, detailReadFailed);
  } else
#endif
  {
    const std::string title = renderer.truncatedText(renderer.filenameFontId(UI_12_FONT_ID), chapter,
                                                     contentWidth - DETAIL_SIDE_MARGIN * 2, EpdFontFamily::BOLD);
    const int titleX = contentX + (contentWidth - renderer.getTextWidth(renderer.filenameFontId(UI_12_FONT_ID),
                                                                        title.c_str(), EpdFontFamily::BOLD)) /
                                      2;
    renderer.drawText(renderer.filenameFontId(UI_12_FONT_ID), titleX, 15 + contentY, title.c_str(), true,
                      EpdFontFamily::BOLD);
  }

  const int lineStep = renderer.getLineHeight(renderer.filenameFontId(UI_10_FONT_ID)) + DETAIL_LINE_GAP;
  const int textX = contentX + DETAIL_SIDE_MARGIN;
  const int firstLine = detailPage * detailLinesPerPage;
  const int lastLine = std::min(static_cast<int>(detailLines.size()), firstLine + detailLinesPerPage);
  int y = textStartY;
  const int fontId = renderer.filenameFontId(UI_10_FONT_ID);
  if (detailReadFailed) {
    renderer.drawText(fontId, textX, y, tr(STR_CLIPPING_READ_FAILED));
  }
  for (int i = firstLine; i < lastLine; i++) {
    clippingDetail::withLineText(detailText, detailLines[i], [this, fontId, textX, y](const char* text) {
      renderer.drawText(fontId, textX, y, text);
    });
    y += lineStep;
  }

  const int detailPageCount = getDetailPageCount();
  if (detailPageCount > 1) {
    char pageBuf[16];
    snprintf(pageBuf, sizeof(pageBuf), "%d/%d", detailPage + 1, detailPageCount);
    const int pageLabelWidth = renderer.getTextWidth(SMALL_FONT_ID, pageBuf);
    int pageLabelY = safe.y + safe.height - 35;
#if CROSSINK_APP_CAP_TOUCH
    if (showTouchControls) {
      pageLabelY = actions.container.y - metrics.verticalSpacing - renderer.getLineHeight(SMALL_FONT_ID);
    }
#endif
    renderer.drawText(SMALL_FONT_ID, contentX + contentWidth - DETAIL_SIDE_MARGIN - pageLabelWidth, pageLabelY,
                      pageBuf);
  }

#if CROSSINK_APP_CAP_TOUCH
  if (showTouchControls) {
    const char* labels[] = {detailReadFailed ? tr(STR_RETRY) : tr(STR_GO_TO_TEXT), tr(STR_GO_TO_TEXT)};
    TouchActionButtons::draw(renderer, actions, labels, 0, -1, UI_10_FONT_ID);
    return;
  }
#endif

  const auto labels = mappedInput.mapLabels(
      mappedInput.withBackArrow(tr(STR_BACK)), detailReadFailed ? tr(STR_RETRY) : tr(STR_GO_TO_TEXT),
      detailPage > 0 ? tr(STR_DIR_UP) : "",
      detailReadFailed ? tr(STR_GO_TO_TEXT) : detailPage < detailPageCount - 1 ? tr(STR_DIR_DOWN) : "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4, true);
}

void EpubReaderClippingListActivity::render(RenderLock&&) {
  renderer.clearScreen();

  if (initialListRender && CLIPPINGS.clippingCount() > 0) {
    // Publish feedback before app.render() reads and lays out the clipping previews.
    // drawPopup flushes the framebuffer while this render still owns RenderLock.
    GUI.drawPopup(renderer, tr(STR_LOADING));
    renderer.clearScreen();
  }
  initialListRender = false;

  if (detailMode) {
    renderDetail();
    renderer.displayBuffer();
    return;
  }

  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer);
  const Rect header = clippingHeaderRect(renderer, safe, mappedInput);
  if (mappedInput.hasTouchHardware()) {
    TouchHeaderBackButton::draw(renderer, uiTarget, header, tr(STR_CLIPPINGS), true);
  } else {
    GUI.drawHeader(renderer, header, tr(STR_CLIPPINGS), nullptr, true);
  }
  uiReady = false;
  renderUiApp(app, uiTarget);
  uiReady = true;

  renderer.displayBuffer();
}
