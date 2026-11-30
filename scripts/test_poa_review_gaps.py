#!/usr/bin/env python3
"""Check offline review navigation and in-page refresh with a bad record CRC."""
import argparse
from pathlib import Path
import shutil
import struct
import tempfile

from test_poa_stats import (
    REFRESH_BUTTON,
    SELECT_BUTTON,
    SELECT_TOUCH,
    detail_records,
    detail_start,
    finance_fixtures,
    requests,
    require,
    run,
    snapshots,
)

BUTTON_REVIEW = "2200:RIGHT;2600:RIGHT;3000:RIGHT;3400:RIGHT;3800:ENTER;4200:RIGHT;4600:ENTER"
TOUCH_REVIEW = "2300:TAP:0.55,0.76,90;2850:TAP:0.70,0.33,90"


def damage_second_record(work):
    _, slot, raw = snapshots(work, "gn")[-1]
    assert all((1, 11 + i) in detail_records(raw) for i in range(5))
    data = bytearray(raw)
    offset = detail_start(data)
    while offset < len(data):
        _, size, org, entry = struct.unpack_from("<IHBB", data, offset)
        if (org, entry) == (1, 12):
            data[offset] ^= 1  # Only this record's checksum is damaged.
            slot.write_bytes(data)
            return
        offset += 8 + size
    raise AssertionError("Missing second Kansas review record")


def check(buttons, touch, root):
    clean = root / "intact"
    sparse = root / "one-unreadable"
    run(buttons, clean, f"{SELECT_BUTTON};{REFRESH_BUTTON};6900:QUIT", reply=finance_fixtures(), label="seed")
    shutil.copytree(clean / "fs_", sparse / "fs_")
    damage_second_record(sparse)
    choose_second = f"{SELECT_BUTTON};{BUTTON_REVIEW};5000:RIGHT;5400:ENTER;5900:BACK;6300:QUIT"
    for folder, ordinal in ((clean, 1), (sparse, 2)):
        log = run(buttons, folder, choose_second, label="offline-buttons")
        require(log, f"Dashboard page 13 (chain 1, org 1, item {ordinal})", "Dashboard back to page 12 focus 1")
        assert not requests(folder)

    if touch:
        # Tap past the first row, using the same Review route as the full Poa suite.
        choose_second_touch = f"{SELECT_TOUCH};{TOUCH_REVIEW};3350:TAP:0.50,0.40,90;4000:QUIT"
        for folder, ordinal in ((clean, 1), (sparse, 2)):
            log = run(touch, folder, choose_second_touch, label="offline-touch")
            require(log, f"Dashboard page 13 (chain 1, org 1, item {ordinal})")
            assert not requests(folder)

    # Previous from the first row wraps to the Refresh row on the incomplete list.
    actions = (f"{SELECT_BUTTON};{BUTTON_REVIEW};5000:LEFT;5400:ENTER;6000:ENTER;"
               "10000:RIGHT;10400:ENTER;10900:QUIT")
    log = run(buttons, sparse, actions, reply=finance_fixtures(advance=1), label="refresh-from-review")
    assert [name for name, _ in requests(sparse)] == ["arb", "gnosis", "arb-rpc", "gnosis-rpc"]
    require(log, "Dashboard page 13 (chain 1, org 1, item 1)")
    repaired = detail_records(snapshots(sparse, "gn")[-1][2])
    assert b"Kansas Blockchain review item 2\n" in repaired[(1, 12)]
    print("PASS review gaps, record ordinals, and in-page refresh")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--buttons", required=True, type=Path)
    parser.add_argument("--touch", type=Path)
    parser.add_argument("--work", type=Path, help="Parent directory for retained fixture logs and SD images")
    args = parser.parse_args()
    buttons = args.buttons.resolve()
    touch = args.touch.resolve() if args.touch else None
    if args.work:
        args.work.mkdir(parents=True, exist_ok=True)
        check(buttons, touch, Path(tempfile.mkdtemp(prefix="review-gaps-", dir=args.work)).resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="review-gaps-") as work:
            check(buttons, touch, Path(work))


if __name__ == "__main__":
    main()
