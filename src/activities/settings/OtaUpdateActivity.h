#pragma once

#include "I18nKeys.h"
#include "activities/Activity.h"
#include "activities/ScreenTransitionRefresh.h"
#include "network/OtaUpdater.h"

class OtaUpdateActivity : public Activity {
#ifdef SIMULATOR
  friend struct ScreenCalibrationSmokeTest;
#endif
  enum State {
    WIFI_SELECTION,
    CHECKING_FOR_UPDATE,
    WAITING_CONFIRMATION,
    UPDATE_IN_PROGRESS,
    NO_UPDATE,
    FAILED,
    FINISHED,
    SHUTTING_DOWN
  };

  State state = WIFI_SELECTION;
  ScreenTransitionRefresh screenTransitionRefresh;
  OtaUpdater::Progress progress;
  int lastProgressStep = -2;
  StrId failureMessage = StrId::STR_UPDATE_FAILED;
  OtaUpdater updater;

  void onWifiSelectionComplete(bool success);
  void runUpdateInstall();

 public:
  explicit OtaUpdateActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("OtaUpdate", renderer, mappedInput), updater() {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return state == CHECKING_FOR_UPDATE || state == UPDATE_IN_PROGRESS; }
  bool skipLoopDelay() override { return true; }  // Prevent power-saving mode
};
