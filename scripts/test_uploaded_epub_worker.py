#!/usr/bin/env python3
"""Check the optimized EPUB worker through a running X4 Pro simulator portal."""
import argparse
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.error import HTTPError, URLError
from urllib.parse import urlencode
from urllib.request import Request, urlopen
from zipfile import ZIP_STORED, ZipFile

from test_web_rename_state import available_port

ROOT = Path(__file__).resolve().parents[1]


def archive(entries):
    original = ROOT / "test/epubs/test_reader_rendering_matrix.epub"
    out = io.BytesIO(original.read_bytes())
    with ZipFile(out, "a", compression=ZIP_STORED) as book:
        book.writestr("META-INF/crossink/optimizer-v1.json", "{}")
        for entry in range(entries):
            book.writestr(f"OEBPS/media/figure-{entry}.png", b"")
    return out.getvalue()


def check(program, root):
    card = root / "fs_"
    card.mkdir()
    port = available_port()
    base = f"http://127.0.0.1:{port}"

    def request(path, method="GET", body=None, headers=None):
        message = Request(base + path, data=body, headers=headers or {}, method=method)
        try:
            response = urlopen(message, timeout=5)
        except HTTPError as error:
            response = error
        with response:
            return response.status, response.read()

    def status(path, method="GET", expected=200, **kwargs):
        code, data = request(path, method, **kwargs)
        assert code == expected, (path, method, code, data)
        return json.loads(data)

    def upload(name, contents):
        boundary = "crossink-worker-fixture"
        body = (
            f'--{boundary}\r\nContent-Disposition: form-data; name="file"; filename="{name}"\r\n'
            f"Content-Type: application/epub+zip\r\n\r\n"
        ).encode() + contents + f"\r\n--{boundary}--\r\n".encode()
        result = request("/upload?path=%2F", "POST", body, {"Content-Type": f"multipart/form-data; boundary={boundary}"})
        assert result[0] == 200, result
        assert (card / name).read_bytes() == contents

    def enqueue(endpoint, name):
        result = status(endpoint, "POST", expected=202, body=urlencode({"path": "/" + name}).encode())
        assert result["status"] == "queued", result

    def wait_for(endpoint, target, allowed):
        deadline = time.monotonic() + 20
        while True:
            result = status(endpoint)
            if result["status"] == target:
                return
            assert result["status"] in allowed and time.monotonic() < deadline, (target, result)
            time.sleep(0.002)

    env = dict(
        os.environ,
        SDL_VIDEODRIVER="dummy",
        CROSSPOINT_SIM_SD=str(card),
        CROSSPOINT_SIM_HTTP_PORT=str(port),
        CROSSPOINT_SIM_SILENT_REBOOT_MAGIC=str(0xC1EAB007),
        CROSSPOINT_SIM_SILENT_REBOOT_TARGET="6",
        CROSSPOINT_SIM_SILENT_REBOOT_PAYLOAD="2",
    )
    for key in ("CROSSPOINT_SIM_INPUT_SCRIPT", "CROSSINK_SIMULATOR_SMOKE_TEST"):
        env.pop(key, None)

    with (root / "simulator.log").open("w") as log:
        process = subprocess.Popen([str(program)], cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 45
            while True:
                try:
                    assert status("/api/status")["canPrepareUploadedEpub"]
                    break
                except (OSError, URLError):
                    assert process.poll() is None and time.monotonic() < deadline, "Portal failed to start"
                    time.sleep(0.1)

            first = "/api/prepare-uploaded-epub?id=1111111111111111"
            second = "/api/prepare-uploaded-epub?id=2222222222222222"
            data = archive(30000)
            upload("Long.epub", data)
            enqueue(first, "Long.epub")
            wait_for(first, "preparing", {"queued"})
            assert status("/api/status")["canPrepareUploadedEpub"]
            assert status("/api/files", expected=503)["error"] == "preparation_in_progress"
            assert status(first, "DELETE")["status"] in {"cancelling", "cancelled"}
            wait_for(first, "cancelled", {"cancelling"})
            assert (card / "Long.epub").read_bytes() == data
            assert request("/api/files")[0] == 200

            data = archive(0)
            upload("Regular.epub", data)
            enqueue(second, "Regular.epub")
            assert status(first, "DELETE", expected=404)["error"] == "unknown_preparation"
            wait_for(second, "ready", {"queued", "preparing"})
            assert status(second, "DELETE")["status"] == "ready"
            assert (card / "Regular.epub").read_bytes() == data
            print("PASS portal polling, SD exclusion, cancellation, ownership handoff, and saved EPUBs")
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--program", type=Path, required=True)
    parser.add_argument("--work", type=Path, help="Parent directory for retained simulator logs and SD data")
    args = parser.parse_args()
    if args.work:
        args.work.mkdir(parents=True, exist_ok=True)
        check(args.program.resolve(), Path(tempfile.mkdtemp(prefix="prepare-portal-", dir=args.work)).resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="prepare-portal-") as work:
            check(args.program.resolve(), Path(work))


if __name__ == "__main__":
    main()
