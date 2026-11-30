#!/usr/bin/env python3
"""Run release-fix activity paths against an in-memory card and a recorded display."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def source(path):
    return (ROOT / path).read_text()


def between(text, first, last):
    start = text.index(first)
    return text[start:text.index(last, start)]


def definition(text, name):
    return between(text, name, "\n}") + "\n}"


book = source("src/activities/home/BookActions.cpp")
xtc = source("lib/Xtc/Xtc.cpp")
reader = source("src/activities/reader/XtcReaderActivity.cpp")
clipping = source("src/activities/reader/EpubReaderClippingListActivity.cpp")
ota = source("src/activities/settings/OtaUpdateActivity.cpp")
manager = source("src/activities/ActivityManager.cpp")
settings = source("src/activities/settings/SettingsActivity.cpp")
web = source("src/network/CrossPointWebServer.cpp")
main = source("src/main.cpp")
transfer = source("src/activities/network/CrossPointWebServerActivity.cpp")
calibre = source("src/activities/network/CalibreConnectActivity.cpp")
ota_render = definition(ota, "void OtaUpdateActivity::render")

assert main.index("renderer.setFadingFix(") < main.index("activityManager.begin(")
assert "setFadingFix(" not in main[main.index("void loop() {"):]
assert "if (fadingFix != previousFadingFix) activityManager.setFadingFix(fadingFix);" in web
assert "updater.currentProgress()" not in ota_render
assert "I18N.get(*actionFeedback)" in source("src/activities/library/LibraryActivity.cpp")

functions = [
    "namespace BookActions {",
    definition(book, "bool deleteFile("),
    definition(book, "void clearFileMetadata("),
    "}",
    definition(source("src/activities/home/FileBrowserActivity.cpp"), "void FileBrowserActivity::promptDeleteFile"),
    definition(source("src/activities/library/LibraryActivity.cpp"), "void LibraryActivity::promptDeleteBook"),
    between(xtc, "const atomic_file::Operations progressFileOps", "constexpr size_t BMP_2BIT_HEADER_SIZE"),
    definition(xtc, "void writeLe32("),
    definition(xtc, "bool Xtc::readProgress"),
    definition(xtc, "bool Xtc::writeProgress"),
    definition(reader, "bool XtcReaderActivity::saveProgress"),
    definition(reader, "void XtcReaderActivity::loadProgress"),
    definition(reader, "bool XtcReaderActivity::drawCurrentPageToBuffer"),
    definition(clipping, "void EpubReaderClippingListActivity::openSelectedDetail"),
    definition(clipping, "void EpubReaderClippingListActivity::jumpToSelectedClipping"),
    "void EpubReaderClippingListActivity::confirm() {",
    between(clipping, "    if (CLIPPINGS.clippingCount() > 0 && selectedIndex >= 0", "    return;\n  }"),
    "}",
    "void EpubReaderClippingListActivity::tapAction(const int actionIndex) {\n"
    "  const Rect safe{};\n  const ThemeMetrics metrics{};\n  int touchX = actionIndex, touchY = 0;",
    between(clipping, "      const auto actions = touchDetailActions(safe, metrics, detailReadFailed);",
            "      detailTouchTop = header.y"),
    "}",
    "void OtaUpdateActivity::renderProgress() {\n"
    "  const Rect safe{};\n  const ThemeMetrics metrics{};\n  constexpr int top = 0, height = 12, pageWidth = 480;",
    between(ota_render, "  const auto frameProgress = progress;", "\n  }\n") + "\n  }",
    between(ota, "  } else if (state == UPDATE_IN_PROGRESS) {", "  } else if (state == NO_UPDATE) {").removeprefix("  } else "),
    "  }\n  renderer.displayBuffer();\n}",
    between(ota, "void OtaUpdateActivity::runUpdateInstall()", "  if (res != OtaUpdater::OK) {"),
    "  assert(res == OtaUpdater::OK);\n}",
    definition(manager, "void ActivityManager::setFadingFix"),
    "void SettingsActivity::toggleFadingFix() {\n"
    "  const SettingInfo setting{&CrossPointSettings::fadingFix};\n"
    "  const bool currentValue = SETTINGS.*(setting.valuePtr);",
    between(settings, "    if (setting.valuePtr == &CrossPointSettings::fadingFix)", "  } else if (setting.type == SettingType::ENUM"),
    "}",
    definition(transfer, "void CrossPointWebServerActivity::exitToOrigin"),
    between(calibre, "void CalibreConnectActivity::loop()", "\n  if (webServer && webServer->isRunning()) {") + "\n}",
]

with tempfile.TemporaryDirectory(prefix="crossink-release-fixes-") as temp:
    out = Path(temp)
    (out / "Production.inc").write_text("\n\n".join(functions))
    executable = out / "regressions"
    json_sax = ROOT / "freeink-sdk/libs/network/JsonSax"
    subprocess.run([
        os.environ.get("CXX", "c++"), "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=undefined", "-fno-sanitize-recover=undefined",
        "-I" + str(out), "-I" + str(ROOT), "-I" + str(ROOT / "lib/Serialization"),
        "-I" + str(ROOT / "test/library_builder/stubs"), "-I" + str(json_sax / "include"),
        str(ROOT / "test/firmware_release_fixes/FirmwareReleaseFixesTest.cpp"),
        str(ROOT / "lib/Serialization/AtomicFile.cpp"), str(ROOT / "lib/JsonParser/ReleaseJsonParser.cpp"),
        str(json_sax / "src/StreamingJsonParser.cpp"), "-o", str(executable),
    ], check=True)
    subprocess.run([str(executable)], check=True)

print("PASS deletion, XTC rollback and sleep preview, clipping retry, OTA frames, fading fix, and transfer Back")
