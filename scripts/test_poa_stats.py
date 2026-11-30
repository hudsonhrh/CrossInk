#!/usr/bin/env python3
"""Exercise the native Poa dashboard with scripted button and touch input."""

import argparse
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import time
import zlib

DASHBOARD = 6
MINIMAL = 5
WALLET = "0xa6f4d9f44dd980b7168d829d5f74c2b00a46b2c9"
POA = "0xa71879ef0e38b15fe7080196c0102f859e0ca8e7b8c0703ec8df03c66befd069"
PARK = "0x3721271eb827a52a5adf676136d302efe19c34e72f08e080b07b225eecf27d78"
KANSAS = "0xc0f2765d555e21bfad5c6b05accef86a5758e0dee3e9a5b4ee3c3f3069c2102e"
HIDDEN = {
    "0x9c22ff5f21f0b81b113e63f7db6da94fedef11b2119b4088b89664fb9a3cb658": "Test",
    "0x4da432f1ecd4c0ac028ebde3a3f78510a21d54087b161590a63080d33b702b8d": "Test2",
    "0x204558076efb2042ebc9b034aab36d85d672d8ac1fa809288da5b453a4714aae": "Test3",
    "0x9e199fafc1079dfb2b375cdac741cefb6c51d5f471f8afffa517442b6160463c": "Test5",
    "0x263b2b29f392647f0fb8ddbb26f099e812ab4ba2777e5e07b906277164181f6b": "Test6",
    "0xf8eb3652e8f049128d4e3c9315875697f42990714f5e3410f15458805cc9073c": "tkrjehbcuebc",
}
MANAGER = "0x681f29751724d2bed331d3eb35e0c9b1c57af9f0"
HUBS = ("0xd6659bcafadcb9cc2f57b7ae923c7f1ca4438a11", "0xdef1038c297493c0b5f82f0cdb49e929b53b4108")
ARB_USDC = "0xaf88d065e77c8cc2239327c5edb3a432268e5831"
GNOSIS_USDC = "0xddafbb505ad214d7b80b1f830fccc89b60fb7a83"
GNOSIS_BREAD = "0xa555d5344f6fb6c65da19e403cb4c1ec4a1a5ee3"
SELECT_BUTTON = "800:BACK;1150:UP;1500:ENTER"
SELECT_TOUCH = "800:SWIPE:0.50,0.72,0.50,0.43,160;1500:TAP:0.50,0.465,100"
REFRESH_BUTTON = "2050:UP;2450:ENTER;3200:ENTER"
REFRESH_TOUCH = "2300:TAP:0.75,0.958,100;3200:ENTER"
EPOCH = int(time.time()) - 1800
LONG_TEXT = "This e-reader description wraps across a page without losing its place. " * 45 + "End of description."
DEMO_HASH = "0x668ea656f0f460bc2e3a6c5d153ab0db37f005ea11d3cf10e13cabe15b236860"
DEMO_CID = "QmVEzTLUyZsa1UvR4BVxJ4TXoGXNxzaZM975Ne2s8qynud"
SHARED_ACTIVITY = "0x000000000000000000000000000000000000abcd"


def hx(value, size):
    return f"0x{value:0{size * 2}x}"


def meta(block, epoch=None):
    return {"block": {"number": block, "timestamp": epoch}, "hasIndexingErrors": False}


def protocol(chain, block, epoch, *, identity=WALLET):
    users = [(SHARED_ACTIVITY, epoch)]
    if chain == "arb":
        users.append((SHARED_ACTIVITY.upper(), epoch - 1))
    users.extend(((hx(2 if chain == "arb" else 4, 20), epoch - 30 * 86400),
                  (hx(3, 20), epoch - 30 * 86400 - 1)))
    return {
        "_meta": meta(block, epoch),
        "orgRegistryContracts": [{"totalOrgs": "1" if chain == "arb" else "9"}],
        "universalAccountRegistries": [{
            "totalAccounts": "43",
            "identity": [] if identity is None else [{"id": identity, "user": identity, "username": "hudsonhrh"}],
        }],
        "paymasterHubContracts": [{
            "id": HUBS[chain == "gnosis"],
            "totalFeesCollected": str(10**18),
            "solidarityDistributionPaused": chain == "gnosis",
            "donations": [{"id": hx(1, 36), "amount": str(10**17)}],
            "orgConfigs": [{
                "orgId": POA, "totalSolidarityReceived": "600000000",
                "stats": {"totalUserOps": "9", "totalGasSponsored": str(2 * 10**17)},
            }],
        }],
        "users": [{"address": address, "lastActiveAt": str(at)} for address, at in users],
        "managers": [],
        "bounties": [],
        "claims": [],
        "openBounties": [],
    }


def org_record(ident, name, *, migrated=True):
    return {
        "id": ident, "name": name, "topHatId": "999", "taskManager": {"id": MANAGER},
        "membershipAuthority": {"id": hx(1, 20), "isRouterBound": True, "cutoverAt": "12"} if migrated else None,
    }


def role(number, org):
    return {
        "id": f"{number:03d}-{WALLET}", "user": WALLET, "accepted": True, "ruleKind": "Grant",
        "emailVerified": False, "vouchCount": 0, "vouchEpoch": "0", "authority": {"id": hx(1, 20)},
        "subject": {"subjectId": str(2**68 + number), "name": "Member", "defaultAllow": False,
                    "vouchConfig": None, "role": {"isUserRole": True}},
        "organization": org,
    }


def hat(number, org):
    return {
        "id": f"{number:03d}-{WALLET}", "wearer": WALLET, "isActive": True,
        "role": {"name": "Steward", "isUserRole": True, "hat": {"active": True}, "organization": org},
        "wearerEligibility": {"eligible": True, "standing": True},
    }


def proposal(number, title, *, cast=False, latest=False):
    return {
        "proposalId": str(number), "title": title, "startTimestamp": str(EPOCH - 30),
        "endTimestamp": str(EPOCH - 1 if latest else EPOCH + 3200 + number * 100),
        "status": "Executed" if latest else "Active", "createdAtBlock": "98", "isValid": None,
        "metadata": {"description": f"Proposal description for {title}. " + LONG_TEXT[:1200]},
        "votes": [{"voter": WALLET}] if cast else [],
    }


def review_row(manager, index, name="Poa", *, width=1):
    ident = f"{manager}-{index:0{width}d}"
    return {
        "id": ident, "taskManager": manager, "title": f"{name} review item {index + 1}",
        "status": "Submitted", "project": {"title": "Public Projects", "deleted": False},
        "payout": "18000000000000000000", "metadataHash": DEMO_HASH, "submissionHash": DEMO_HASH,
        "metadata": {"id": f"{ident}-{DEMO_CID}", "description": "Task brief."},
        "latestSubmission": {"metadata": {"id": f"{ident}-{DEMO_CID}", "description": "Indexed submission."}},
    }


def org_details(org, block, votes, completed, claimed, review, *, opened=False):
    ident, name = org["id"], org["name"]
    manager = org["taskManager"]["id"]
    hybrid = proposal(1, f"{name} builder grant", cast=False, latest=not opened)
    direct = proposal(2, f"{name} documentation milestone", cast=True)
    def past_ballot(contract):
        return [{
            "id": f"{name}-{contract}-1", "voter": WALLET, "votedAt": str(EPOCH - 4),
            "proposal": {"title": f"{name} history", "metadata": {"description": "Ballot description."}, contract: {"organization": {"id": ident}}},
        }] if votes else []

    return {
        "_meta": meta(block),
        "organization": {
            "id": ident, "name": name, "taskManager": {"id": manager},
            "metadata": {"description": f"{name} builds public goods.", "useTokenSymbol": ident == PARK},
            "participationToken": {"symbol": "PARK"}, "activity": [{"lastActiveAt": str(EPOCH - 50)}],
            "hybridVoting": {"id": hx(3, 20), "open": [hybrid, hybrid] if opened else [], "latest": [hybrid],
                             "executed": [] if opened else [hybrid]},
            "directDemocracyVoting": {"id": hx(4, 20), "open": [direct], "latest": [direct]} if opened else None,
        },
        "review": [review_row(manager, i, name) for i in range(review)],
        "me": {
            "id": f"{ident}-{WALLET}", "address": WALLET, "totalVotes": str(votes),
            "totalTasksCompleted": str(completed),
            "assignedTasks": [{
                "id": f"{manager}-{i}", "title": f"{name} claimed task {i + 1}",
                "status": "Submitted" if i == 1 else "Assigned", "taskManager": manager, "assignee": WALLET,
                "assignedAt": str(EPOCH - 20 - i), "submittedAt": str(EPOCH - 8) if i == 1 else None,
                "project": {"deleted": ident == PARK, "title": "Public Projects"},
                "payout": "1234500000000000000",
                "bountyPayout": ("1234567" if ident == POA else "125000000000000000") if not i else "0",
                "bountyToken": ARB_USDC if ident == POA else GNOSIS_BREAD,
                "claimDeadline": str(EPOCH + 3600), "absoluteDeadline": str(EPOCH + 7200),
                "metadataHash": DEMO_HASH if i != 1 else hx(42, 32),
                "submissionHash": DEMO_HASH if i == 1 else None,
                "metadata": {"id": f"{manager}-{i}-{DEMO_CID}",
                             "description": LONG_TEXT if not i else f"{name} submitted description" if i == 1 else None},
            } for i in range(claimed)],
            "hybridVotes": past_ballot("hybridVoting"),
            "ddvVotes": past_ballot("directDemocracyVoting"),
        },
    }


def fixtures(*, identity=WALLET, advance=0, extras=(), include_park=True):
    poa = org_record(POA, "Poa")
    park = org_record(PARK, "Decentral Park")
    park["taskManager"]["id"] = hx(20, 20)
    kansas = org_record(KANSAS, "Kansas Blockchain")
    kansas["taskManager"]["id"] = hx(21, 20)
    arb, gnosis = 100 + advance, 200 + advance
    g_roles = [role(i + 1, org_record(ident, label)) for i, (ident, label) in enumerate(HIDDEN.items())]
    if include_park:
        g_roles.extend((role(9, park), role(10, park)))
    g_roles.extend((role(11, kansas), role(12, kansas)))
    g_roles.append(role(13, org_record(hx(119, 32), "Revoked membership")))
    g_roles[-1]["ruleKind"] = "Ban"
    g_hats = [hat(1, park), hat(2, kansas)]  # Folded roles win after cutover.
    response = {
        "arb-protocol": protocol("arb", arb, EPOCH + advance),
        "gnosis-protocol": protocol("gnosis", gnosis, EPOCH + advance + 1, identity=identity),
        "arb-members": {"_meta": meta(arb), "roles": [role(1, poa)], "hats": [hat(1, poa)]},
        "gnosis-members": {"_meta": meta(gnosis), "roles": g_roles, "hats": g_hats},
        f"arb-{POA}": org_details(poa, arb, 7, 6, 3, 0, opened=True),
        f"gnosis-{PARK}": org_details(park, gnosis, 13, 0, 3, 2),
        f"gnosis-{KANSAS}": org_details(kansas, gnosis, 18, 0, 0, 5),
    }
    for number, (chain, org) in enumerate(extras, 20):
        response[f"{chain}-members"]["hats"].append(hat(number, org))
        response[f"{chain}-{org['id']}"] = org_details(org, arb if chain == "arb" else gnosis, 1, 0, 1, 0)
    batch = {}
    for chain in ("arb", "gnosis"):
        data = response[f"{chain}-protocol"]
        members = response[f"{chain}-members"]
        data.update(roles=members["roles"], hats=members["hats"], review=[], people=[])
        for key, row in response.items():
            if not key.startswith(f"{chain}-0x"):
                continue
            if row["organization"]["id"] == POA and chain == "arb":
                data.update(pin=row["organization"], pinUser=row["me"])
            else:
                data["people"].append(dict(row["me"], organization=row["organization"]))
            data["review"].extend(row["review"])
        data["people"].sort(key=lambda row: row["id"])
        data["review"].sort(key=lambda row: row["id"])
        data["originals"] = []
        if chain == "arb":
            example = data["pinUser"]["assignedTasks"][1]
            example["metadataHash"], example["submissionHash"] = DEMO_HASH, hx(42, 32)
            example["metadata"] = None
            data["originals"].append({"id": example["id"] + "-" + DEMO_CID,
                                      "description": "Original Poa task description"})
        batch[chain] = data
    return batch


# The simulator's curl adapter exercises the same POST payloads as hardware.
# Fixtures intentionally return hidden IDs despite the server-side optimization.
FIXTURE_CURL = """#!/usr/bin/env python3
import json
import os
from pathlib import Path
import subprocess
import sys
import time

args = sys.argv[1:]
root = Path(os.environ["POA_TEST_HTTP"])
request = json.loads(args[args.index("--data-binary") + 1])
chain = "gnosis" if "gnosis" in args[-1] else "arb"
name = chain + "-rpc" if isinstance(request, list) else chain
with (root / "requests.jsonl").open("a") as out:
    print(json.dumps([name, request]), file=out)
with (root / f"{name}.request.json").open("w") as out:
    out.write(args[args.index("--data-binary") + 1])
target = Path(args[args.index("-o") + 1])
if os.environ.get("POA_TEST_LIVE"):
    started = time.monotonic()
    ip = os.environ.get("POA_TEST_GRAPH_IP")
    resolve = ["--resolve", f"api.studio.thegraph.com:443:{ip}"] if ip else []
    result = subprocess.run(["/usr/bin/curl", "-4", "--http1.1", *resolve, *args], capture_output=True)
    with (root / "timing.jsonl").open("a") as out:
        print(json.dumps([name, round((time.monotonic() - started) * 1000), result.returncode]), file=out)
    if target.exists():
        with (root / "responses.jsonl").open("a") as out:
            print(json.dumps([name, target.read_text()]), file=out)
    sys.stdout.buffer.write(result.stdout)
    sys.stderr.buffer.write(result.stderr)
    sys.exit(result.returncode)
reply = json.loads((root / "fixtures.json").read_text()).get(name)
if os.environ.get("POA_TEST_DELAY"):
    time.sleep(float(os.environ["POA_TEST_DELAY"]))
if reply is None:
    target.write_bytes(b"")
    print("503")
elif isinstance(reply, str):
    target.write_text(reply)
    print("200")
else:
    target.write_text(json.dumps(reply if isinstance(request, list) else {"data": reply}, separators=(",", ":")))
    print("200")
"""


def run(program, work, actions, *, reply=None, theme=DASHBOARD, captures=None, label="run", live=False, delay=None):
    state = work / "fs_/.crosspoint"
    state.mkdir(parents=True, exist_ok=True)
    # Keep scripted navigation independent from the simulator's sleep/wake lifecycle.
    settings_file = state / "crossink-settings.json"
    settings = json.loads(settings_file.read_text()) if settings_file.exists() else {}
    settings.update(uiTheme=theme, sleepTimeoutMinutes=31)
    settings_file.write_text(json.dumps(settings))
    pad = int(os.environ.get("POA_TEST_BOOT_PAD_MS", 0))
    if pad:
        actions = ";".join(f"{int(ms) + pad}:{event}"
                           for ms, event in (step.split(":", 1) for step in actions.split(";")))
        captures = {ms + pad: path for ms, path in captures.items()} if captures else None
    (state / "state.json").write_text(json.dumps({"showBootScreen": False, "releaseNotesSeen": 65535}))
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("CROSSPOINT_SIM_", "CROSSINK_SIM_", "CROSSINK_SIMULATOR_"))}
    env.update(SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software", CROSSPOINT_SIM_WAKE_REASON="power",
               CROSSPOINT_SIM_WIFI_NETWORKS="Poa QA:-35:open", CROSSPOINT_SIM_INPUT_SCRIPT=actions)
    root = work / "http"
    root.mkdir(exist_ok=True)
    for name in ("requests.jsonl", "responses.jsonl", "timing.jsonl", "arb.request.json", "gnosis.request.json",
                 "arb-rpc.request.json", "gnosis-rpc.request.json"):
        (root / name).unlink(missing_ok=True)
    (root / "fixtures.json").write_text(json.dumps(reply or {}))
    curl = root / "curl"
    curl.write_text(FIXTURE_CURL)
    curl.chmod(0o755)
    env.update(PATH=f"{root}:{env['PATH']}", POA_TEST_HTTP=str(root))
    if live:
        env["POA_TEST_LIVE"] = "1"
    if delay:
        env["POA_TEST_DELAY"] = str(delay)
    if captures:
        for path in captures.values():
            path.unlink(missing_ok=True)
        env["CROSSPOINT_SIM_SCREENSHOTS"] = ";".join(f"{ms}:{path}" for ms, path in captures.items())
    try:
        result = subprocess.run([str(program)], cwd=work, env=env, capture_output=True, text=True, timeout=40 + pad / 1000)
    except subprocess.TimeoutExpired as error:
        (work / f"{label}.log").write_bytes((error.stdout or b"") + (error.stderr or b""))
        raise
    log = result.stdout + result.stderr
    (work / f"{label}.log").write_text(log)
    require(log, "Entering activity: Home")
    assert result.returncode == 0, log
    if captures:
        missing = [str(path) for path in captures.values() if not path.is_file()]
        assert not missing, f"Missing screenshots in {label}: {missing}\n{log}"
    return log


def require(log, *texts):
    for text in texts:
        assert text in log, f"Missing {text!r}\n{log}"


def requests(work):
    trace = work / "http/requests.jsonl"
    return [json.loads(line) for line in trace.read_text().splitlines()] if trace.exists() else []


def snapshots(work, chain):
    result = []
    for file in (work / "fs_/.crosspoint").glob(f"poa_dashboard_v6_{chain}*"):
        raw = file.read_bytes()
        if len(raw) < 7504:
            continue
        marker, sequence, payload_crc, header_crc = struct.unpack_from("<4I", raw)
        if not marker:
            continue
        version = (marker - 0x504F4100) // 2
        assert version in (6, 7, 8, 9, 10) and marker == 0x504F4100 + 2 * version + (chain == "gn")
        assert header_crc == zlib.crc32(raw[:12]) and payload_crc == zlib.crc32(raw[16:detail_start(raw)])
        assert int.from_bytes(raw[7501:7504], "little") == len(raw)
        result.append((sequence, file, raw))
    return sorted(result)


def protocol_fields(raw):
    protocol_block = struct.unpack_from("<I", raw, 36)[0]
    adoption = struct.unpack_from("<QQIIHHBBH", raw, 48)
    solidarity = struct.unpack_from("<QQIBBB", raw, 80)
    sponsorship = struct.unpack_from("<QQIBB", raw, 104)
    return protocol_block, adoption, solidarity, sponsorship


def detail_start(raw):
    version = (struct.unpack_from("<I", raw)[0] - 0x504F4100) // 2
    return {6: 7504, 7: 7568, 8: 7600, 9: 8320, 10: 8320}[version]


def work_fields(raw):
    assert detail_start(raw) >= 7568
    return (struct.unpack_from("<IIHHB", raw, 7504), struct.unpack_from("<QIIIB", raw, 7520),
            struct.unpack_from("<QIIIB", raw, 7544))


def open_fields(raw):
    assert detail_start(raw) >= 7600
    return struct.unpack_from("<QIIIB3xI", raw, 7568)


def detail_records(raw):
    records = {}
    offset = detail_start(raw)
    while offset < len(raw):
        crc, size, org, entry = struct.unpack_from("<IHBB", raw, offset)
        start = offset + 8
        offset = start + size
        record = raw[start:offset]
        assert len(record) == size and zlib.crc32(record) == crc
        assert record[:2] == bytes((org, entry)) and record[-1] == 0
        records[(org, entry)] = record
    return records


def bounty(record):
    return bool(record[5]), record[181:273].split(b"\x00", 1)[0]


def union_fields(raw):
    return struct.unpack_from("<IIIB3x", raw, 7488)


def v4_slot(file, raw, *, hidden=False, empty=False):
    file.parent.mkdir(parents=True, exist_ok=True)
    payload = raw[16:7488]
    if hidden:
        payload = payload.replace(PARK.encode(), next(iter(HIDDEN)).encode())
        assert payload != raw[16:7488]
    if empty:
        payload = bytearray(payload)
        struct.pack_into("<H", payload, 32 + 24, 0)
    marker, seq = struct.unpack_from("<2I", raw)
    header = struct.pack("<3I", 0x504F4108 + (marker & 1), seq, zlib.crc32(payload))
    file.write_bytes(header + struct.pack("<I", zlib.crc32(header)) + payload)


def legacy_detail_records(raw):
    # Organization review rows first appear in cache v10.
    return {key: record for key, record in detail_records(raw).items() if key[1] < 11}


def older_detail_slot(file, raw, version):
    details = bytearray()
    for (org, entry), record in legacy_detail_records(raw).items():
        details += struct.pack("<IHBB", zlib.crc32(record), len(record), org, entry) + record
    end = {6: 7504, 7: 7568, 8: 7600, 9: 8320}[version]
    payload = raw[16:7501] + (end + len(details)).to_bytes(3, "little") + raw[7504:end]
    payload = bytearray(payload)
    for org in range(6):
        payload[377 + org * 1224] &= ~0x40
    marker, seq = struct.unpack_from("<2I", raw)
    header = struct.pack("<3I", 0x504F4100 + 2 * version + (marker & 1), seq, zlib.crc32(payload))
    file.write_bytes(header + struct.pack("<I", zlib.crc32(header)) + payload + details)


def legacy_slot(file, arb, gnosis):
    file.parent.mkdir(parents=True, exist_ok=True)
    payload = struct.pack("<QQIIHHHH", *arb) + struct.pack("<QQIIHHHH", *gnosis)
    record = struct.pack("<II", 1, zlib.crc32(payload)) + payload + struct.pack("<I", 1)
    file.write_bytes(record + struct.pack("<I", zlib.crc32(record)))


def cached_blocks(work):
    return {p.name: (p.stat().st_mtime_ns, p.read_bytes())
            for p in (work / "fs_/.crosspoint").glob("poa_dashboard_v[456]_*")}


def button_nav(start):
    actions = []
    def add(button):
        actions.append(f"{start + len(actions) * 300}:{button}")
    for button in ("ENTER", "RIGHT", "RIGHT", "BACK", "RIGHT", "ENTER", "ENTER", "ENTER",
                   "BACK", "BACK", "RIGHT", "ENTER", "ENTER", "BACK", "BACK", "RIGHT", "ENTER",
                   "RIGHT", "ENTER", "BACK", "BACK", "BACK", "RIGHT", "ENTER", "RIGHT", "ENTER", "BACK",
                   "RIGHT", "ENTER", "BACK", "BACK", "RIGHT", "ENTER", "BACK", "RIGHT", "ENTER",
                   "BACK", "BACK", "QUIT"):
        add(button)
    return ";".join(actions)


def exercise(buttons, touch, root):
    work = root / "buttons"
    end = "7100:QUIT"
    refresh = f"{SELECT_BUTTON};{REFRESH_BUTTON};{end}"
    log = run(buttons, root / "minimal", f"{SELECT_BUTTON};2800:QUIT", theme=MINIMAL)
    assert "Entering activity: PoaStats" not in log
    log = run(buttons, work, refresh, reply=fixtures(), label="initial")
    require(log, "Chain 0 indexed block 100", "Chain 1 indexed block 200",
            "Profile totals organizations=3 claimed=6 ballots=38 completed=6",
            "Poa: votes=2 review=0 tasks=3", "Decentral Park: votes=0 review=2 tasks=3",
            "Kansas Blockchain: votes=0 review=5 tasks=0")
    trace = requests(work)
    assert [name for name, _ in trace] == ["arb", "gnosis"], trace
    for name, req in trace:
        assert all((ident in req["variables"]["exclude"]) == (name == "gnosis") for ident in HIDDEN)
        assert req["variables"]["wallet"] == WALLET and req["variables"]["pinned"] == (name == "arb")
        assert all(field in req["query"] for field in ("identity:accounts", "roles:subjectMemberships",
                   "hats:roleWearers", "assignedTasks", "hybridVoting", "directDemocracyVoting", "totalUserOps",
                   "totalSolidarityReceived", "users(first:17,orderBy:lastActiveAt,orderDirection:desc)"))
    saved = snapshots(work, "ar")[-1][2]
    assert bounty(detail_records(saved)[(0, 1)]) == (False, b"+1.234567 USDC")
    assert all(x in saved for x in (b"1.2345", b"1.234567 USDC", b"End of description.", b"Original Poa task description",
                                     b"Poa builds public goods.", b"Proposal description", b"Ballot description."))
    assert not any(ident.encode() in snapshots(work, "gn")[-1][2] for ident in HIDDEN)
    for chain, block, epoch, state in (("ar", 100, EPOCH, 1), ("gn", 200, EPOCH + 1, 2)):
        protocol_block, adoption, fund, ops = protocol_fields(snapshots(work, chain)[-1][2])
        assert protocol_block == block and adoption[2:5] == (epoch, block, 2)
        assert adoption[6:8] == (1, 3)
        assert fund == (1_100_000_000, 0, epoch, 1, 5, state)
        assert ops == (9, 200_000_000, epoch, 1, 1)
    assert union_fields(snapshots(work, "ar")[-1][2]) == (EPOCH, 100, 200, 3)
    before = cached_blocks(work)
    log = run(buttons, work, f"{SELECT_BUTTON};{button_nav(2100)}", label="offline-buttons",
              captures={1990: work / "exact-restart-overview.bmp", 2350: work / "exact-restart-adoption.bmp"})
    require(log, "Protocol sheet 1", "Protocol sheet 2", "Dashboard page 7", "Dashboard page 8",
            "Dashboard page 6 (chain 0", "Dashboard page 6 (chain 1", "Dashboard page 9 (chain 0, org 0, item 1)",
            "Dashboard back to page 0 focus 1", "Vote detail mode=1 stage=1 ballot=1",
            "Vote detail mode=2 stage=1 ballot=2")
    assert not requests(work) and "WifiSelection" not in log and before == cached_blocks(work)

    touch_work = root / "touch"
    log = run(touch, touch_work, f"{SELECT_TOUCH};{REFRESH_TOUCH};{end}", reply=fixtures(identity=None), label="identity-fallback")
    require(log, "Profile totals organizations=3 claimed=6 ballots=38 completed=6")
    assert [name for name, _ in requests(touch_work)] == ["arb", "gnosis"]

    gcache = snapshots(touch_work, "gn")[-1][2]
    assert b"Decentral Park submitted description" in gcache
    assert b"PARK" in gcache
    touch_before = cached_blocks(touch_work)
    touch_nav = (
        "2200:TAP:0.48,0.20,90;2600:TAP:0.83,0.958,90;3000:SWIPE:0.75,0.45,0.25,0.45,130;"
        "3400:TAP:0.05,0.067,90;3800:TAP:0.48,0.43,90;4200:TAP:0.50,0.22,90;4600:TAP:0.45,0.50,90;"
        "5000:TAP:0.05,0.067,90;5400:TAP:0.05,0.067,90;5800:TAP:0.50,0.32,90;6200:TAP:0.50,0.22,90;"
        "6600:TAP:0.05,0.067,90;7000:TAP:0.05,0.067,90;7400:TAP:0.50,0.41,90;"
        "7800:TAP:0.05,0.067,90;8200:TAP:0.05,0.067,90;8600:TAP:0.55,0.61,90;9000:TAP:0.50,0.47,90;"
        "9400:TAP:0.05,0.067,90;9800:TAP:0.50,0.59,90;10200:QUIT"
    )
    log = run(touch, touch_work, f"{SELECT_TOUCH};{touch_nav}", label="offline-touch",
              captures={8820: touch_work / "open-votes.bmp", 9280: touch_work / "unrecorded-ballot.bmp",
                        10090: touch_work / "recorded-ballot.bmp"})
    require(log, "Protocol sheet 2", "Dashboard page 3", "Dashboard page 7 (chain 1, org 0",
            "Dashboard page 8", "Vote detail mode=1 stage=1 ballot=1", "Vote detail mode=2 stage=1 ballot=2")
    assert not requests(touch_work) and touch_before == cached_blocks(touch_work)

    payload = fixtures(advance=1)
    partial = payload["arb"]
    partial["pin"]["hybridVoting"] = None
    partial["review"].append(review_row(MANAGER, 1))
    partial["pinUser"]["totalVotes"] = "8"
    partial["pinUser"]["assignedTasks"][0]["metadata"]["id"] = "wrong-task-" + DEMO_CID
    hub = partial["paymasterHubContracts"][0]
    hub["donations"] = None
    hub["orgConfigs"][0]["stats"]["totalUserOps"] = "10"
    partial["users"] = None
    partial["orgRegistryContracts"][0]["totalOrgs"] = "2"
    payload["arb"] = json.dumps({"data": partial, "errors": [
        {"path": ["pin", "hybridVoting", "open", 0, "title"], "message": "Vote resolver unavailable"},
        {"path": ["paymasterHubContracts", 0, "donations"], "message": "Donation resolver unavailable"},
        {"path": ["users"], "message": "Activity resolver unavailable"},
    ]})
    payload["gnosis"] = None
    log = run(buttons, work, refresh, reply=payload, label="partial",
              captures={6650: work / "retained-pair-overview.bmp"})
    require(log, "Chain 0 indexed block 101", "Poa: votes=2 review=1 tasks=3 ballots=2",
            "Profile totals organizations=3 claimed=6 ballots=39 completed=6")
    assert cached_blocks(work)["poa_dashboard_v6_gn"] == before["poa_dashboard_v6_gn"]
    latest = snapshots(work, "ar")[-1]
    refreshed = protocol_fields(latest[2])
    former = protocol_fields(before["poa_dashboard_v6_ar"][1])
    assert refreshed[0] == 101 and refreshed[1][0] == 2 and refreshed[1][1:] == former[1][1:]
    assert refreshed[2] == former[2]
    assert union_fields(latest[2]) == (EPOCH + 1, 100, 200, 3)
    assert refreshed[3] == (10, 200_000_000, EPOCH + 1, 1, 1)
    assert b"Poa builder grant." in latest[2] and b"End of description." not in latest[2]
    newest = latest[1]
    newest.write_bytes(newest.read_bytes()[:-10])
    log = run(buttons, work, f"{SELECT_BUTTON};3000:QUIT", label="torn-write")
    require(log, "Invalid dashboard cache slot", "Loaded dashboard blocks Arbitrum=100 Gnosis=200")
    assert not requests(work)

    split = root / "split"
    cache = split / "fs_/.crosspoint"
    cache.mkdir(parents=True)
    for name, (_, raw) in before.items():
        (cache / name).write_bytes(raw)
    payload = fixtures(advance=1200)
    partial = payload["arb"]
    partial["orgRegistryContracts"] = None
    partial["universalAccountRegistries"][0]["totalAccounts"] = None
    partial["users"] = [{"address": hx(i, 20), "lastActiveAt": str(EPOCH + 1200)} for i in range(1, 5)]
    payload["arb"] = json.dumps({"data": partial, "errors": [
        {"path": ["orgRegistryContracts"], "message": "Registry resolver unavailable"},
        {"path": ["universalAccountRegistries", 0, "totalAccounts"], "message": "Accounts resolver unavailable"},
    ]})
    payload["gnosis"] = None
    log = run(buttons, split, refresh, reply=payload, label="split",
              captures={6650: split / "stale-counterpart-overview.bmp"})
    require(log, "Chain 0 indexed block 1300", "Adoption unavailable on chain 0")
    latest = snapshots(split, "ar")[-1][2]
    assert protocol_fields(latest)[1][:5] == (1, 43, EPOCH + 1200, 1300, 4)
    assert union_fields(latest) == (EPOCH, 100, 200, 3)
    split_before = cached_blocks(split)
    log = run(touch, split, f"{SELECT_TOUCH};2200:TAP:0.48,0.20,90;3100:QUIT", label="split-restart",
              captures={1975: split / "stale-restart-overview.bmp", 2700: split / "stale-restart-adoption.bmp"})
    require(log, "Loaded dashboard blocks Arbitrum=1300 Gnosis=200", "Dashboard page 1")
    assert not requests(split) and cached_blocks(split) == split_before

    # Reorder two retained organizations while a new block fails to resolve
    # Park's sections. Kansas must get its new detail under its new slot index.
    reordered = root / "reordered"
    cache = reordered / "fs_/.crosspoint"
    cache.mkdir(parents=True)
    for name, (_, raw) in before.items():
        (cache / name).write_bytes(raw)
    payload = fixtures(advance=10)
    gnosis = payload["gnosis"]
    park = next(user for user in gnosis["people"] if user["organization"]["id"] == PARK)
    park_index = gnosis["people"].index(park)
    for row in gnosis["roles"]:
        if row["organization"]["id"] == PARK:
            row["organization"]["name"] = "Z Park"
    park["organization"].update(name="Z Park", metadata=None, activity=None, hybridVoting=None)
    park["assignedTasks"] = park["hybridVotes"] = None
    kansas = next(user for user in gnosis["people"] if user["organization"]["id"] == KANSAS)
    kansas["organization"]["metadata"]["description"] = "New Kansas description"
    payload["gnosis"] = json.dumps({"data": gnosis, "errors": [
        {"path": ["people", park_index, "organization", field], "message": "Resolver unavailable"}
        for field in ("metadata", "activity", "hybridVoting")
    ]})
    run(buttons, reordered, refresh, reply=payload, label="reordered-partial-details")
    previous = detail_records(before["poa_dashboard_v6_gn"][1])
    refreshed = detail_records(snapshots(reordered, "gn")[-1][2])
    assert b"New Kansas description" in refreshed[(0, 0)]
    for entry in (0, 1, 2, 3, 5, 8):
        old, new = previous[(0, entry)], refreshed[(1, entry)]
        assert old[1:12] == new[1:12] and old[16:] == new[16:]
        assert struct.unpack_from("<I", new, 12)[0] == 210
    assert [chain for chain, _ in requests(reordered)] == ["arb", "gnosis"]

    old_v5 = root / "v5"
    old_v5_state = old_v5 / "fs_/.crosspoint"
    old_v5_state.mkdir(parents=True)
    for name, (_, raw) in before.items():
        chain = name[-2:]
        previous = raw[16:7501] + b"\x00" * 3
        header = struct.pack("<3I", 0x504F410A + (chain == "gn"), 1, zlib.crc32(previous))
        (old_v5_state / f"poa_dashboard_v5_{chain}").write_bytes(header + struct.pack("<I", zlib.crc32(header)) + previous)
    v5_before = cached_blocks(old_v5)
    log = run(buttons, old_v5, f"{SELECT_BUTTON};2100:RIGHT;2450:ENTER;2800:ENTER;3150:ENTER;3800:QUIT",
              label="v5-restart", captures={3450: old_v5 / "v5-task.bmp"})
    require(log, "Loaded dashboard blocks Arbitrum=100 Gnosis=200", "Dashboard page 7")
    assert not requests(old_v5) and cached_blocks(old_v5) == v5_before

    migrated = root / "v1"
    legacy_slot(migrated / "fs_/.crosspoint/poa_stats_v1.bin", (1, 10, EPOCH, 50, 55, 3, 67, 0), (0,) * 8)
    log = run(buttons, migrated, f"{SELECT_BUTTON};2200:ENTER;2900:BACK;3600:QUIT", label="legacy")
    require(log, "Loaded dashboard blocks Arbitrum=50 Gnosis=0", "Dashboard page 1")
    assert not requests(migrated) and not cached_blocks(migrated)
    log = run(touch, migrated, f"{SELECT_TOUCH};2200:TAP:0.48,0.20,90;3100:QUIT", label="legacy-touch",
              captures={2800: migrated / "legacy-touch-adoption.bmp"})
    require(log, "Loaded dashboard blocks Arbitrum=50 Gnosis=0", "Dashboard page 1")
    assert not requests(migrated) and not cached_blocks(migrated)

    orgs = [("arb", org_record(next(iter(HIDDEN)), "Test", migrated=False))]
    orgs.extend(("gnosis", org_record(hx(i, 32), "Test" if i == 1 else f"New organization {i}", migrated=False))
                for i in range(1, 7))
    orgs.extend(("arb", org_record(hx(i, 32), f"Community {i}", migrated=False)) for i in range(10, 14))
    bounded = root / "bounded"
    payload = fixtures(extras=orgs)
    payload["arb"]["users"] = [
        {"address": hx(1 + i // 2, 20), "lastActiveAt": str(EPOCH - i)} for i in range(17)
    ]
    log = run(buttons, bounded, refresh, reply=payload, label="slots",
              captures={6650: bounded / "bounded-v5-overview.bmp"})
    require(log, "Chain 1 personal membership: 6 organizations (bounded)",
            "Profile totals organizations=12 claimed=15 ballots=47 completed=6")
    trace = requests(bounded)
    assert [name for name, _ in trace] == ["arb", "gnosis"]
    assert b"New organization 2" in snapshots(bounded, "gn")[-1][2]
    assert b"Test\x00" in snapshots(bounded, "ar")[-1][2]
    assert b"Revoked membership" not in snapshots(bounded, "gn")[-1][2]
    assert protocol_fields(snapshots(bounded, "ar")[-1][2])[1][4:8] == (9, 0, 3, 3)
    assert union_fields(snapshots(bounded, "ar")[-1][2]) == (EPOCH, 100, 200, 10)

    interim = root / "interim-cache" / "fs_/.crosspoint/poa_dashboard_v4_gn"
    v4_slot(interim, snapshots(bounded, "gn")[-1][2], hidden=True)
    log = run(buttons, root / "interim-cache", f"{SELECT_BUTTON};3000:QUIT", label="interim-cache")
    require(log, "Invalid dashboard cache slot", "Loaded dashboard blocks Arbitrum=0 Gnosis=0")
    assert not requests(root / "interim-cache")

    for name, source, empty in (("v4-bounded", snapshots(bounded, "ar")[-1][2], False),
                                ("v4-empty", before["poa_dashboard_v6_ar"][1], True)):
        case = root / name
        v4_slot(case / "fs_/.crosspoint/poa_dashboard_v4_ar", source, empty=empty)
        v4_slot(case / "fs_/.crosspoint/poa_dashboard_v4_gn", before["poa_dashboard_v6_gn"][1])
        cache_before = cached_blocks(case)
        log = run(touch, case, f"{SELECT_TOUCH};2200:TAP:0.48,0.20,90;3100:QUIT", label=name,
                  captures={2000: case / f"{name}-overview.bmp", 2740: case / f"{name}-adoption.bmp"})
        require(log, "Loaded dashboard blocks Arbitrum=100 Gnosis=200", "Dashboard page 1")
        assert not requests(case) and cached_blocks(case) == cache_before

    bounded_before = cached_blocks(bounded)
    # The crowded overview leaves two previews and the All organizations row.
    move_to_last = ["RIGHT"] * 4 + ["ENTER"] + ["RIGHT"] * 11 + ["ENTER", "BACK", "QUIT"]
    actions = ";".join(f"{2100 + i * 275}:{press}" for i, press in enumerate(move_to_last))
    log = run(buttons, bounded, f"{SELECT_BUTTON};{actions}", label="paginate")
    require(log, "Dashboard page 3", "Dashboard page 6 (chain 1, org 5", "Dashboard back to page 3 focus 11")
    assert not requests(bounded) and bounded_before == cached_blocks(bounded)

    payload = fixtures(advance=2, include_park=False)
    log = run(buttons, work, refresh, reply=payload, label="membership-removal")
    require(log, "Profile totals organizations=2 claimed=3 ballots=25 completed=6")
    assert PARK.encode() not in snapshots(work, "gn")[-1][2]

    payload = fixtures(advance=3, include_park=False)
    for row in payload["gnosis"]["roles"]:
        if row["organization"]["id"] == KANSAS:
            row["organization"]["taskManager"] = None
    for row in payload["gnosis"]["people"]:
        if row["organization"]["id"] == KANSAS:
            row["organization"]["taskManager"] = None
    log = run(buttons, work, refresh, reply=payload, label="removed-task-manager")
    require(log, "Kansas Blockchain: votes=0 review=0 tasks=0")

    log = run(buttons, root / "conflict", refresh, reply=fixtures(identity=hx(9, 20)), label="other-owner")
    require(log, "Profile totals organizations=1 claimed=3 ballots=7 completed=6")
    assert b"Kansas Blockchain" not in snapshots(root / "conflict", "gn")[-1][2]
    missing = fixtures(identity=None)
    missing["arb"]["universalAccountRegistries"][0]["identity"] = []
    log = run(buttons, root / "missing", refresh, reply=missing, label="missing-owner")
    require(log, "Profile totals organizations=0 claimed=0 ballots=0 completed=0")
    assert b"Poa claimed task" not in snapshots(root / "missing", "ar")[-1][2]

    large = fixtures()
    large["gnosis"] = " " * (256 * 1024 + 1)
    log = run(buttons, root / "large", refresh, reply=large, label="oversize",
              captures={6650: root / "large" / "missing-chain-overview.bmp"})
    require(log, "Chain 0 indexed block 100", "HTTPS POST chain 1 failed")
    assert not snapshots(root / "large", "gn")
    assert union_fields(snapshots(root / "large", "ar")[-1][2]) == (EPOCH, 0, 0, 0)

    empty = root / "empty-activity"
    payload = fixtures()
    for name in ("arb", "gnosis"):
        payload[name]["users"] = []
    log = run(touch, empty, f"{SELECT_TOUCH};{REFRESH_TOUCH};8600:QUIT", reply=payload, label="complete-empty",
              captures={7700: empty / "empty-pair-overview.bmp"})
    require(log, "Chain 0 indexed block 100", "Chain 1 indexed block 200")
    assert union_fields(snapshots(empty, "ar")[-1][2]) == (EPOCH, 100, 200, 0)
    assert all(protocol_fields(snapshots(empty, chain)[-1][2])[1][4:8] == (0, 0, 1, 3)
               for chain in ("ar", "gn"))

    log = run(buttons, root / "cancelled", f"{SELECT_BUTTON};{REFRESH_BUTTON};3750:BACK;6200:QUIT",
              reply=fixtures(), delay=1, label="cancellation")
    assert len(requests(root / "cancelled")) == 1 and not snapshots(root / "cancelled", "ar"), log
    detail_work = root / "detail-bounds"
    payload = fixtures()
    payload["arb"]["review"] = [review_row(MANAGER, i, width=3) for i in range(65)]
    task0, task1, task2 = payload["arb"]["pinUser"]["assignedTasks"]
    long_text = ("Long UTF-8 words and an empty line follow.\n\n" + "élargissement" * 24 + "\n" + "שלום" * 70
                 + "\nNext paragraph.\n" + LONG_TEXT + " " + "字" * 900)
    task0["metadata"]["description"] = long_text
    newline_text = "First line.\n" + "\n" * 3500 + "Beyond the page limit."
    payload["arb"]["originals"][0]["description"] = newline_text
    task1["bountyToken"], task1["bountyPayout"] = hx(99, 20), "987654321"
    task2["bountyToken"], task2["bountyPayout"] = GNOSIS_BREAD, "125000000000000000"
    park = next(user for user in payload["gnosis"]["people"] if user["organization"]["id"] == PARK)
    park["organization"].update(metadata=None, activity=[], hybridVoting=None)
    gn_tasks = park["assignedTasks"]
    gn_tasks[1]["bountyToken"], gn_tasks[1]["bountyPayout"] = GNOSIS_USDC.upper(), "42"
    gn_tasks[2]["bountyToken"], gn_tasks[2]["bountyPayout"] = ARB_USDC, "1234567"
    run(buttons, detail_work, refresh, reply=payload, label="detail-bounds")
    assert [name for name, _ in requests(detail_work)] == ["arb", "gnosis"]
    cache = snapshots(detail_work, "ar")[-1][2]
    arb = detail_records(cache)
    assert [bounty(arb[(0, entry)]) for entry in (1, 2, 3)] == [
        (False, b"+1.234567 USDC"), (True, b"+987654321"), (True, b"+125000000000000000")]
    clipped = long_text.encode()[:4096].decode(errors="ignore").encode()
    assert arb[(0, 1)][3] == 1 and arb[(0, 1)][273:-1] == clipped
    assert arb[(0, 2)][3] == 0 and arb[(0, 2)][273:-1] == newline_text.encode()
    gn_cache = snapshots(detail_work, "gn")[-1][2]
    park_offset = gn_cache.index(PARK.encode())
    park_index = (park_offset - 144) // 1224
    assert struct.unpack_from("<QQ", gn_cache, park_offset + 232) == (13, 0)
    gnosis = detail_records(gn_cache)
    assert (park_index, 0) not in gnosis
    assert [bounty(gnosis[(park_index, entry)]) for entry in (1, 2, 3)] == [
        (False, b"+0.125 BREAD"), (False, b"+0.000042 USDC"), (True, b"+1234567")]
    org_offset = cache.index(POA.encode())
    assert struct.unpack_from("<H", cache, org_offset + 248)[0] == 0xc000 + 65
    assert sum(org == 0 and entry >= 11 for org, entry in arb) == 6
    detail_nav = (
        "2200:RIGHT;2550:ENTER;2900:ENTER;3250:ENTER;3650:RIGHT;4050:BACK;"
        "4450:RIGHT;4850:ENTER;5250:LEFT;5650:BACK;6050:RIGHT;6450:ENTER;6850:BACK;"
        "7250:BACK;7650:BACK;8050:RIGHT;8450:RIGHT;8850:ENTER;9250:LEFT;9650:ENTER;10200:QUIT"
    )
    log = run(buttons, detail_work, f"{SELECT_BUTTON};{detail_nav}", label="detail-pagination", captures={
        3520: detail_work / "task-long.bmp", 3920: detail_work / "task-long-continuation.bmp",
        5130: detail_work / "task-unknown-bounty.bmp", 5530: detail_work / "task-page-limit.bmp",
        6730: detail_work / "task-wrong-chain-bounty.bmp", 9930: detail_work / "org-about-participation.bmp",
    })
    require(log, "Dashboard page 7", "Dashboard back to page 4 focus 0", "Dashboard page 10 (chain 1",
            f"Description detail entry=2 bytes={len(newline_text)} pages=96 clipped=1")
    assert not requests(detail_work)
    assert (detail_work / "task-long.bmp").read_bytes() != (detail_work / "task-long-continuation.bmp").read_bytes()
    dense = root / "dense-details"
    payload = fixtures()
    arb = payload["arb"]
    direct = arb["pin"]["directDemocracyVoting"]
    hybrid = arb["pin"]["hybridVoting"]
    about = 'About with "quotes", a backslash \\, escaped controls\tand a surrogate pair 😀. ' + "a" * 3900
    arb["pin"]["metadata"]["description"] = about
    for contract, base_id in ((hybrid, 10), (direct, 20)):
        contract["open"] = [proposal(base_id + i, f"Open {base_id + i}") for i in range(4)]
        for i, row in enumerate(contract["open"]):
            row["metadata"]["description"] = f"Proposal {base_id + i}: " + str(i) * 4000
        contract["latest"] = contract["open"][-1:]
    person = arb["pinUser"]
    for i in range(2):
        row = dict(person["assignedTasks"][0])
        row["id"] = f"{MANAGER}-{3 + i}"
        row["metadata"] = {"id": row["id"] + "-" + DEMO_CID}
        row["assignedAt"] = str(EPOCH - 23 - i)
        person["assignedTasks"].append(row)
    for i, row in enumerate(person["assignedTasks"]):
        if row["metadata"] is not None:
            row["metadata"]["description"] = f"Task {i}: " + ("字" * 1363)
    for kind, contract in (("hybridVotes", "hybridVoting"), ("ddvVotes", "directDemocracyVoting")):
        ballots = person[kind]
        original_vote = ballots[0]
        ballots[:] = [
            dict(original_vote, id=f"ballot-{kind}-{i}", votedAt=str(EPOCH - 5 - i),
                 proposal=dict(original_vote["proposal"], metadata={"description": f"{kind} {i}: " + "x" * 4000}))
            for i in range(3)
        ]
    # Include distinct on-demand descriptions in both the query's pin and people rows.
    park = next(user for user in payload["gnosis"]["people"] if user["organization"]["id"] == PARK)
    for kind in ("hybridVotes", "ddvVotes"):
        park[kind] = [
            dict(park[kind][0], id=f"park-{kind}-{i}", votedAt=str(EPOCH - i),
                 proposal=dict(park[kind][0]["proposal"], metadata={"description": f"Park {kind} {i}: " + "y" * 4000}))
            for i in range(3)
        ]
    for i, row in enumerate(park["assignedTasks"]):
        row["metadata"]["description"] = f"Park task {i}: " + "z" * 4000
    run(buttons, dense, refresh, reply=payload, label="dense-details")
    arb = detail_records(snapshots(dense, "ar")[-1][2])
    assert arb[(0, 0)][273:-1] == about.replace("\t", " ").encode()
    assert arb[(0, 4)][273:-1] == ("Task 3: " + "字" * 1362).encode()
    assert arb[(0, 4)][3] == 1 and (0, 5) in arb and (0, 10) in arb
    gnosis = detail_records(snapshots(dense, "gn")[-1][2])
    assert gnosis[(0, 1)][273:-1].startswith(b"Park task 0:")
    assert gnosis[(0, 10)][273:-1].startswith(b"Park ")
    assert [name for name, _ in requests(dense)] == ["arb", "gnosis"]

    print("PASS native profile scope, exact chain-local filtering, authority and legacy memberships, open votes, "
          "navigation, cross-chain union and bounds, cancellation, partial updates, restart, torn slots, "
          "v5, v4 and v1 offline, bounded review, chain-scoped bounty units, About participation and "
          "UTF-8 description and page limits", flush=True)


def exercise_work(buttons, root):
    other_manager = hx(777, 20)
    zero = hx(0, 20)
    wrapped_xdai = "0xe91d153e0b41518a2ce8dd3d7944fa863463a97d"
    unknown = "0xaf204776c7245bf4147c2612bf6e5972ee483701"  # sDAI is outside fixed cash scope.
    arb_bridged = "0xff970a61a04b1ca14834a43f5de4533ebddb5cc8"
    gnosis_bridged = "0x2a22f9c3b484c3629090feed35f17ff8f88f76f0"
    refresh = f"{SELECT_BUTTON};{REFRESH_BUTTON};7100:QUIT"

    def manager(ident, *projects):
        def task(n):
            return {"n": str(n)}
        return dict(id=ident, projects=[
            dict(last=[] if last is None else [task(last)], todo=[task(n) for n in pending])
            for last, pending in projects
        ])

    def cash_rows(*items, claims=False):
        token_key, amount_key = ("payoutToken", "totalClaimed") if claims else ("bountyToken", "bountyPayout")
        return [dict(id=f"{MANAGER}-{i}", **{token_key: token, amount_key: str(amount)},
                     **({"totalAmount": "99999999999"} if claims else {"status": "Completed", "payout": "99999999999"}))
                for i, (token, amount) in enumerate(items, 1)]

    payload = fixtures()
    arb, gnosis = (payload[c] for c in ("arb", "gnosis"))
    arb["managers"] = [manager(MANAGER, (0, []), (1, [1]))]
    gnosis["managers"] = [manager(hx(0, 20)), manager(other_manager, (0, []), (None, [])),
                          manager(MANAGER, (1, [0]))]
    gnosis["managers"][1]["projects"][0].update(deleted=True, unknown={"nested": [None]})
    gnosis["managers"][2]["projects"][0]["todo"][0]["unknown"] = {"ignored": False}
    arb["bounties"] = cash_rows((ARB_USDC, 1_234_567), (arb_bridged, 10_000), (GNOSIS_BREAD, 10**18))
    arb["claims"] = cash_rows((ARB_USDC, 20_000), (zero, 10**18), claims=True)
    gnosis["bounties"] = cash_rows((GNOSIS_BREAD, 40_000_000_000_000_000), (GNOSIS_USDC, 5_433),
                                   (gnosis_bridged, 40_000), (wrapped_xdai, 29_999_999_999_999_999),
                                   (zero, 10**18), (unknown, 10**18))
    gnosis["claims"] = cash_rows((zero, 2_600_000_000_000_000_001), (hx(99, 20), 10**18), claims=True)
    def offers(token, amount, *, status="Open", deleted=False, manager=MANAGER, task=1):
        return dict(id=f"{manager}-{task}", status=status, bountyToken=token, bountyPayout=str(amount),
                    project={"deleted": deleted}, payout=str(10**24), absoluteDeadline=str(EPOCH - 1))

    def indexed_open(tasks):
        return sorted((row for row in tasks if row["status"] == "Open" and not row["project"]["deleted"]
                       and int(row["bountyPayout"]) > 0), key=lambda row: row["id"])[:129]

    arb["openBounties"] = indexed_open([
        offers(ARB_USDC, 1_234_567), offers(arb_bridged, 10_000, manager=other_manager),
        offers(GNOSIS_BREAD, 10**18, task=2), offers(zero, 10**18, task=3),
        offers(ARB_USDC, 10**9, deleted=True, task=4), offers(ARB_USDC, 0, task=5),
        *(offers(ARB_USDC, 10**9, status=status, task=i)
          for i, status in enumerate(("Assigned", "Submitted", "Completed", "Cancelled"), 6)),
    ])
    gnosis["openBounties"] = indexed_open([
        offers(GNOSIS_BREAD, 30_000_000_000_000_001), offers(GNOSIS_USDC, 5_433, task=2),
        offers(gnosis_bridged, 40_000, task=3), offers(wrapped_xdai, 50_000_000_000_000_000, task=4),
        offers(unknown, 10**18, task=5), offers(ARB_USDC, 10**6, task=6),
    ])
    run(buttons, root, refresh, reply=payload, label="cash-assets", captures={6650: root / "cash-assets.bmp"})
    for _, req in requests(root):
        assert "managers:taskManagers(first:65,orderBy:id){id projects(first:129)" in req["query"]
        assert "last:tasks(first:1,orderBy:taskId,orderDirection:desc){n:taskId}" in req["query"]
        assert "todo:tasks(first:1000,orderBy:taskId,where:{status_not:Completed}){n:taskId}" in req["query"]
        assert 'status:Completed,bountyPayout_gt:"0"' in req["query"] and 'totalClaimed_gt:"0"' in req["query"]
        assert 'openBounties:tasks(first:129,orderBy:id,where:{status:Open,bountyPayout_gt:"0",project_:{deleted:false}})' in req["query"]
        assert 'claims:distributions(first:129,orderBy:id,where:{totalClaimed_gt:"0"}){id payoutToken totalClaimed}' in req["query"]
    assert [chain for chain, _ in requests(root)] == ["arb", "gnosis"]
    cache = {c: snapshots(root, c)[-1][2] for c in ("ar", "gn")}
    assert work_fields(cache["ar"]) == ((EPOCH, 100, 2, 1, 1), (1_244_567_000, 0, EPOCH, 100, 1),
                                       (20_000_000, 0, EPOCH, 100, 1))
    assert work_fields(cache["gn"]) == ((EPOCH + 1, 200, 3, 2, 1), (115_432_999, 999_999_999, EPOCH + 1, 200, 1),
                                       (2_600_000_000, 1, EPOCH + 1, 200, 1))
    assert open_fields(cache["ar"]) == (1_244_567_000, 0, EPOCH, 100, 1, 200)
    assert open_fields(cache["gn"]) == (125_433_000, 1, EPOCH + 1, 200, 1, 100)
    # The paid sources carry into $3.98, independently of the $1.37 open offers.
    log = run(buttons, root, f"{SELECT_BUTTON};2200:ENTER;3200:QUIT", label="cash-reboot",
              captures={1930: root / "cash-reboot.bmp", 2820: root / "cash-details.bmp"})
    require(log, "Loaded dashboard blocks Arbitrum=100 Gnosis=200", "Dashboard page 1")
    assert not requests(root)

    v7 = root / "v7-migration"
    v7_sd = v7 / "fs_/.crosspoint"
    v7_sd.mkdir(parents=True)
    for chain, raw in cache.items():
        older_detail_slot(v7_sd / f"poa_dashboard_v6_{chain}", raw, 7)
        older = snapshots(v7, chain)[-1][2]
        assert work_fields(older) == work_fields(raw) and detail_records(older) == legacy_detail_records(raw)
    v7_before = cached_blocks(v7)
    log = run(buttons, v7, f"{SELECT_BUTTON};{button_nav(2100)}", label="v7-reboot",
              captures={2000: v7 / "unknown-open.bmp"})
    require(log, "Loaded dashboard blocks Arbitrum=100 Gnosis=200", "Dashboard page 7", "Dashboard page 9",
            "Description detail entry=1 bytes=")
    assert not requests(v7) and cached_blocks(v7) == v7_before

    broken_open = fixtures(advance=1)
    broken_open["arb"]["openBounties"] = [dict(arb["openBounties"][-1], project={"deleted": True})]
    broken_open["gnosis"]["openBounties"] = [dict(gnosis["openBounties"][0], status="Assigned")]
    log = run(buttons, v7, refresh, reply=broken_open, label="invalid-open-rows")
    require(log, "openBounties unavailable on chain 0", "openBounties unavailable on chain 1")
    for chain in ("ar", "gn"):
        upgraded = snapshots(v7, chain)[-1][2]
        assert open_fields(upgraded) == (0, 0, 0, 0, 0, 0) and detail_records(upgraded)
    assert all((v7_sd / name).read_bytes() == raw for name, (_, raw) in v7_before.items())

    empty = fixtures(advance=2)
    empty["gnosis"]["openBounties"] = [offers(zero, 10**18)]
    run(buttons, v7, refresh, reply=empty, label="known-zero-open",
        captures={6650: v7 / "known-zero-open.bmp"})
    assert open_fields(snapshots(v7, "ar")[-1][2]) == (0, 0, EPOCH + 2, 102, 1, 202)
    assert open_fields(snapshots(v7, "gn")[-1][2]) == (0, 0, EPOCH + 3, 202, 1, 102)

    capped = fixtures(advance=3)
    capped["arb"]["openBounties"] = indexed_open([offers(ARB_USDC, 10_000, task=i) for i in range(129)])
    run(buttons, v7, refresh, reply=capped, label="bounded-open", captures={6650: v7 / "bounded-open.bmp"})
    assert open_fields(snapshots(v7, "ar")[-1][2]) == (1_290_000_000, 0, EPOCH + 3, 103, 3, 203)

    legacy = root / "v6-migration"
    sd = legacy / "fs_/.crosspoint"
    sd.mkdir(parents=True)
    for chain, raw in cache.items():
        older_detail_slot(sd / f"poa_dashboard_v6_{chain}", raw, 6)
    prior = cached_blocks(legacy)
    log = run(buttons, legacy, f"{SELECT_BUTTON};{button_nav(2100)}", label="v6-details",
              captures={1930: legacy / "unknown-work.bmp"})
    require(log, "Loaded dashboard blocks Arbitrum=100 Gnosis=200", "Dashboard page 7", "Dashboard page 9")
    assert not requests(legacy) and cached_blocks(legacy) == prior

    partial = fixtures(advance=1)
    fresh = partial["arb"]
    # The highest IDs represent 1,506 lifetime creations despite a tiny projection.
    # The first manager's lower project peak must not be counted twice.
    fresh["managers"] = [manager(other_manager, (300, []), (1500, [501, 1500])),
                         manager(MANAGER, (4, [0]))]
    fresh["bounties"] = [arb["bounties"][0]] * 2
    fresh["claims"] = [arb["claims"][0]] * 2
    fresh.pop("openBounties")
    partial["gnosis"] = None
    log = run(buttons, root, refresh, reply=partial, label="lifetime-growth",
              captures={6650: root / "partial-retained.bmp"})
    require(log, "bounties unavailable on chain 0", "claims unavailable on chain 0")
    saved = work_fields(snapshots(root, "ar")[-1][2])
    assert saved[0] == (EPOCH + 1, 101, 1506, 1503, 1) and saved[1:] == work_fields(cache["ar"])[1:]
    assert snapshots(root, "gn")[-1][2] == cache["gn"]
    assert open_fields(snapshots(root, "ar")[-1][2]) == (*open_fields(cache["ar"])[:-1], 0)
    log = run(buttons, root, f"{SELECT_BUTTON};2200:ENTER;3200:QUIT", label="growth-reboot",
              captures={1975: root / "partial-open-reboot.bmp"})
    require(log, "Loaded dashboard blocks Arbitrum=101 Gnosis=200", "Dashboard page 1")
    assert not requests(root) and work_fields(snapshots(root, "ar")[-1][2]) == saved

    rejected = fixtures(advance=1)
    fresh = rejected["arb"]
    fresh["managers"] = [manager(MANAGER, (0, []), (1, [0]))]
    fresh["bounties"] = [dict(arb["bounties"][0], status="Submitted")]
    fresh["claims"] = cash_rows((ARB_USDC, 10**30), claims=True)
    fresh["openBounties"] = arb["openBounties"]
    rejected["arb"] = json.dumps({"data": fresh, "errors": [{"path": ["claims", 0, "totalClaimed"]},
                                                          {"path": ["openBounties", 0, "bountyPayout"]}]})
    del rejected["gnosis"]["managers"]
    run(buttons, legacy, refresh, reply=rejected, label="migrate-partial", captures={6650: legacy / "partial.bmp"})
    assert snapshots(legacy, "ar")[-1][0] == 2
    assert work_fields(snapshots(legacy, "ar")[-1][2]) == ((0, 0, 0, 0, 0), (0, 0, 0, 0, 0), (0, 0, 0, 0, 0))
    assert detail_records(snapshots(legacy, "ar")[-1][2])
    assert work_fields(snapshots(legacy, "gn")[-1][2])[0] == (0, 0, 0, 0, 0)
    assert open_fields(snapshots(legacy, "ar")[-1][2]) == (0, 0, 0, 0, 0, 0)
    assert open_fields(snapshots(legacy, "gn")[-1][2])[-1] == 0
    assert all((sd / name).read_bytes() == raw for name, (_, raw) in prior.items())

    limits = fixtures(advance=2)
    limits["arb"]["managers"] = [manager(hx(i, 20), (249, list(range(250)))) for i in range(4)]
    limits["gnosis"]["managers"] = [manager(MANAGER, *((None, []) for _ in range(129)))]
    limits["arb"]["claims"] = cash_rows((ARB_USDC, 10**30), claims=True)
    limits["gnosis"]["claims"] = [
        dict(id=f"{MANAGER}-{i}", payoutToken=zero, totalClaimed=str(10**16)) for i in sorted(range(129), key=str)
    ]
    run(buttons, legacy, refresh, reply=limits, label="cash-limits", captures={6650: legacy / "cash-limits.bmp"})
    assert all(work_fields(snapshots(legacy, chain)[-1][2])[0] == (0, 0, 0, 0, 0) for chain in ("ar", "gn"))
    assert work_fields(snapshots(legacy, "ar")[-1][2])[2] == (0, 0, 0, 0, 0)
    assert work_fields(snapshots(legacy, "gn")[-1][2])[2] == (1_290_000_000, 0, EPOCH + 3, 202, 3)
    assert [chain for chain, _ in requests(legacy)] == ["arb", "gnosis"]

    broken = fixtures(advance=3)
    broken["arb"]["managers"] = [manager(hx(i, 20)) for i in range(65)]
    broken["gnosis"]["managers"] = [manager(MANAGER, (90, [2, 2]))]
    run(buttons, root, refresh, reply=broken, label="manager-cap-and-duplicate")
    assert work_fields(snapshots(root, "ar")[-1][2])[0] == saved[0]
    assert work_fields(snapshots(root, "gn")[-1][2])[0] == work_fields(cache["gn"])[0]

    broken = fixtures(advance=4)
    broken["arb"]["managers"] = [manager(MANAGER, (99, []))]
    broken["arb"] = json.dumps({"data": broken["arb"], "errors": [{"path": ["managers", 0, "projects", 0, "todo"]}]})
    broken["gnosis"]["managers"] = [manager(MANAGER, (3, [4]))]
    run(buttons, root, refresh, reply=broken, label="indexed-error-and-out-of-range")
    assert work_fields(snapshots(root, "ar")[-1][2])[0] == saved[0]
    assert work_fields(snapshots(root, "gn")[-1][2])[0] == work_fields(cache["gn"])[0]

    print("PASS protocol growth, settlement, stablecoin units, duplicate rejection, open bounty scope, paired coverage, v6/v7 migration and reboot",
          flush=True)


def finance_fields(raw, org):
    assert detail_start(raw) == 8320
    offset = 7600 + 120 * org
    money = struct.unpack_from("<5Q", raw, offset)
    blocks = struct.unpack_from("<6I", raw, offset + 40)[1::2]
    pct, member, supply, alias = struct.unpack_from("<I24s24sB", raw, offset + 64)
    return money, blocks, pct, member.split(b"\0", 1)[0].decode(), supply.split(b"\0", 1)[0].decode(), alias


def finance_fixtures(advance=0):
    batch = fixtures(advance=advance)
    max_uint = str(2**256 - 1)
    native = hx(0, 20)

    def configure(org, user, executor, balance, supply, rounds):
        org["executorContract"] = {"id": executor}
        org["participationToken"]["totalSupply"] = str(supply)
        user["participationTokenBalance"] = str(balance)
        org["paymentManager"] = {"id": hx(50, 20), "distributionCounter": str(len(rounds) + 1) if rounds else "0",
                                 "distributions": [
            {"distributionId": str(i), "payoutToken": token, "totalAmount": str(total),
             "totalClaimed": str(paid), "status": status}
            for i, (token, total, paid, status) in enumerate(rounds, 1)]}

    pin, pin_user = batch["arb"]["pin"], batch["arb"]["pinUser"]
    configure(pin, pin_user, hx(10, 20), 188 * 10**18, 238 * 10**18, [
        (ARB_USDC, 50_000_000, 12_000_000, "Active"),
        (ARB_USDC, 100_000_000, 6_000_000, "Finalized"),
        (GNOSIS_USDC, 1_000_000, 1_000_000, "Finalized"),
    ])
    pin["holder"] = [{key: pin_user[key] for key in ("id", "address", "participationTokenBalance")}]
    park, kansas = batch["gnosis"]["people"]
    configure(park["organization"], park, hx(19, 20), 0, 105 * 10**18,
              [(native, 4 * 10**18, 10**18, "Active")])
    configure(kansas["organization"], kansas, hx(21, 20), 1, max_uint, [])

    def results(chain_id, values, *, assets):
        result = [{"jsonrpc": "2.0", "id": 0, "result": hex(chain_id)}]
        for i, value in enumerate(values):
            native_quantity = assets == 5 and i % assets == 4
            result.append({"jsonrpc": "2.0", "id": i + 1,
                           "result": hex(value) if native_quantity else hx(value, 32)})
        return list(reversed(result))  # RPC batch responses can arrive out of order.

    for chain in ("arb", "gnosis"):
        block = batch[chain]["_meta"]["block"]
        block["hash"] = hx(block["number"], 32)
    batch["arb-rpc"] = results(42161, [0, 0, 15_000_000, 100_000], assets=2)
    batch["gnosis-rpc"] = results(100, [
        2_000_000, 3_000_000, 4 * 10**18, 5 * 10**18, 6 * 10**18,
        0, 0, 280 * 10**18, 0, 0,
        0, 0, 0, 0, 25 * 10**17,
    ], assets=5)
    batch["arb"]["claims"] = [
        {"id": f"{hx(50, 20)}-{row['distributionId']}", "payoutToken": row["payoutToken"],
         "totalClaimed": row["totalClaimed"]}
        for row in pin["paymentManager"]["distributions"]]
    return batch


def exercise_finance(buttons, touch, root):
    nano = 10**9
    refresh = f"{SELECT_BUTTON};{REFRESH_BUTTON};6900:QUIT"
    fixture = finance_fixtures()
    run(buttons, root, refresh, reply=fixture, label="finance-initial")
    trace = requests(root)
    assert [name for name, _ in trace] == ["arb", "gnosis", "arb-rpc", "gnosis-rpc"]
    for name, calls in trace[2:]:
        chain = name.removesuffix("-rpc")
        assert len(calls) == (5 if chain == "arb" else 16)
        assert calls[0]["method"] == "eth_chainId"
        assert all(call["params"][-1] == {"blockHash": fixture[chain]["_meta"]["block"]["hash"],
                                         "requireCanonical": True} for call in calls[1:])
        native = [call for call in calls if call["method"] == "eth_getBalance"]
        assert len(native) == (0 if chain == "arb" else 3)
        assert all(call["method"] in ("eth_call", "eth_getBalance") for call in calls[1:])

    arb = snapshots(root, "ar")[-1][2]
    gn = snapshots(root, "gn")[-1][2]
    poa, park, kansas = finance_fields(arb, 0), finance_fields(gn, 0), finance_fields(gn, 1)
    assert poa == ((0, 151 * nano // 10, 151 * nano // 10, 18 * nano, 38 * nano),
                   (100, 100, 100), 789915, "188", "238", 0), poa
    assert park == ((20 * nano, 280 * nano, 300 * nano, nano, 3 * nano),
                    (200, 200, 200), 0, "0", "105", 0), park
    assert kansas == ((25 * nano // 10, 25 * nano // 10, 25 * nano // 10, 0, 0),
                      (200, 200, 200), 0, "0.000000000000000001", "1.1579e59", 1), kansas
    assert work_fields(arb)[2][0] == 18 * nano

    before = cached_blocks(root)
    buttons_nav = "2150:DOWN;2500:DOWN;2850:ENTER;3900:ENTER;4550:BACK;5050:QUIT"
    touch_nav = "2300:TAP:0.55,0.61,90;2850:TAP:0.21,0.20,90;3950:TAP:0.05,0.067,90;4550:QUIT"
    for program, select, nav, profile, at in (
            (buttons, SELECT_BUTTON, buttons_nav, "buttons", 4300),
            (touch, SELECT_TOUCH, touch_nav, "touch", 3600)):
        log = run(program, root, f"{select};{nav}", label=f"finance-offline-{profile}",
                  captures={at: root / f"finance-{profile}.bmp"})
        require(log, "Dashboard page 11 (chain 0, org 0, item 0)", "Dashboard back to page 6 focus 1")
        assert requests(root) == [] and before == cached_blocks(root)

    fixture = finance_fixtures(advance=1)
    fixture["arb-rpc"].pop(0)  # Partial batch must keep both earlier pots.
    fixture["arb"]["pin"]["holder"][0]["id"] = f"{PARK}-{WALLET}"
    fixture["arb"]["pin"]["paymentManager"]["distributions"].pop()
    fixture["gnosis-rpc"][-1]["result"] = "0xa4b1"  # Wrong chain.
    fixture["gnosis"]["people"][0]["participationTokenBalance"] = "0"
    fixture["gnosis"]["people"][0]["organization"]["participationToken"]["totalSupply"] = "0"
    fixture["gnosis"]["people"][1]["participationTokenBalance"] = str(2**256)
    log = run(buttons, root, refresh, reply=fixture, label="finance-partial")
    require(log, "Treasury balances unavailable on chain 0", "Treasury balances unavailable on chain 1")
    assert finance_fields(snapshots(root, "ar")[-1][2], 0) == poa
    raw = snapshots(root, "gn")[-1][2]
    assert finance_fields(raw, 0) == (park[0], (200, 201, 201), 0, "0", "0", 0)
    assert finance_fields(raw, 1) == (kansas[0], (200, 201, 200), *kansas[2:])

    fixture = finance_fixtures(advance=2)
    fixture["arb"]["pin"].pop("executorContract")
    fixture["arb"]["pin"]["holder"][0]["participationTokenBalance"] = str(238 * 10**18)
    fixture["gnosis"] = None  # A whole-chain failure must keep its slot byte-for-byte.
    old_gnosis = snapshots(root, "gn")[-1][2]
    run(buttons, root, refresh, reply=fixture, label="finance-chain-failure")
    assert [name for name, _ in requests(root)] == ["arb", "gnosis"]
    assert snapshots(root, "gn")[-1][2] == old_gnosis
    assert finance_fields(snapshots(root, "ar")[-1][2], 0) == (poa[0], (100, 102, 102), 1000000, "238", "238", 0)

    fixture = finance_fixtures(advance=3)
    # A duplicate JSON field with a plausible result must also fail closed.
    fixture["arb-rpc"] = json.dumps(fixture["arb-rpc"]).replace('"result":', '"result":"0x0","result":', 1)
    log = run(buttons, root, refresh, reply=fixture, label="finance-malformed-rpc")
    require(log, "Treasury balances unavailable on chain 0")
    assert finance_fields(snapshots(root, "ar")[-1][2], 0) == (poa[0], (100, 103, 103), *poa[2:])

    prior = root / "prior-v8"
    sd = prior / "fs_/.crosspoint"
    sd.mkdir(parents=True, exist_ok=True)
    for chain, raw in (("ar", arb), ("gn", gn)):
        older_detail_slot(sd / f"poa_dashboard_v6_{chain}", raw, 8)
    log = run(buttons, prior, f"{SELECT_BUTTON};{buttons_nav}", label="v8-finance-offline")
    require(log, "Dashboard page 11 (chain 0, org 0")
    assert not requests(prior) and detail_records(snapshots(prior, "ar")[-1][2]) == legacy_detail_records(arb)
    print("PASS pinned batches, exact shares, aliases, active and finalized Merkle rounds, partial data, chain failure, v8 and offline navigation")


def exercise_review(buttons, touch, root):
    refresh = f"{SELECT_BUTTON};{REFRESH_BUTTON};6900:QUIT"
    live = root / "current"
    reply = finance_fixtures()
    run(buttons, live, refresh, reply=reply, label="review-refresh")
    assert [name for name, _ in requests(live)] == ["arb", "gnosis", "arb-rpc", "gnosis-rpc"]
    ar = snapshots(live, "ar")[-1][2]
    gn = snapshots(live, "gn")[-1][2]
    assert not any(entry >= 11 for _, entry in detail_records(ar))
    records = detail_records(gn)
    assert [sum(org == i and entry >= 11 for org, entry in records) for i in (0, 1)] == [2, 5]
    for i in range(5):
        item = records[(1, 11 + i)]
        assert item[2] == 0 and item[16:81].startswith(b"Public Projects\0")
        assert item[273:-1] == f"Kansas Blockchain review item {i + 1}\nTask brief.\n\n\x1eIndexed submission.".encode()

    button_nav = ("2200:RIGHT;2600:RIGHT;3000:RIGHT;3400:RIGHT;3800:ENTER;4200:RIGHT;4600:ENTER;"
                  "5000:RIGHT;5400:ENTER;5800:BACK;6200:ENTER;6600:BACK;7000:BACK;7400:ENTER;7900:QUIT")
    touch_nav = ("2300:TAP:0.55,0.76,90;2850:TAP:0.70,0.33,90;3350:TAP:0.50,0.30,90;"
                 "3900:TAP:0.05,0.067,90;4450:TAP:0.05,0.067,90;5000:QUIT")
    before = cached_blocks(live)
    for program, select, nav, label in (
            (buttons, SELECT_BUTTON, button_nav, "review-offline-buttons"),
            (touch, SELECT_TOUCH, touch_nav, "review-offline-touch")):
        log = run(program, live, f"{select};{nav}", label=label)
        require(log, "Dashboard page 12 (chain 1, org 1", "Dashboard page 13 (chain 1, org 1",
                "Dashboard back to page 12 focus ", "Dashboard back to page 6 focus 2")
        if program == buttons:
            assert log.count("Dashboard page 13 (chain 1, org 1, item 1)") == 2
        assert not requests(live) and cached_blocks(live) == before

    older = root / "v9"
    sd = older / "fs_/.crosspoint"
    sd.mkdir(parents=True, exist_ok=True)
    for chain, raw in (("ar", ar), ("gn", gn)):
        older_detail_slot(sd / f"poa_dashboard_v6_{chain}", raw, 9)
    legacy_nav = button_nav.split(";5000:")[0]
    log = run(buttons, older, f"{SELECT_BUTTON};{legacy_nav};5000:QUIT", label="review-v9-offline")
    require(log, "Dashboard page 12 (chain 1, org 1")
    assert "Dashboard page 13" not in log and not requests(older)
    run(buttons, older, f"{SELECT_BUTTON};{legacy_nav};5100:ENTER;5800:ENTER;9800:QUIT",
        reply=finance_fixtures(advance=1), label="review-v9-upgrade")
    assert len(requests(older)) == 4
    assert sum(org == 1 and entry >= 11 for org, entry in detail_records(snapshots(older, "gn")[-1][2])) == 5

    reply = finance_fixtures(advance=1)
    reply["gnosis"]["review"][-1]["status"] = "Assigned"
    log = run(buttons, live, refresh, reply=reply, label="review-invalid")
    require(log, "Review queue unavailable")
    retained = detail_records(snapshots(live, "gn")[-1][2])
    for key in ((1, 11 + i) for i in range(5)):
        assert retained[key][:12] == records[key][:12] and retained[key][16:] == records[key][16:]
    reply = finance_fixtures(advance=2)
    reply["gnosis"] = None
    before = snapshots(live, "gn")[-1][2]
    run(buttons, live, refresh, reply=reply, label="review-chain-failure")
    assert snapshots(live, "gn")[-1][2] == before
    bounded = root / "bounded"
    reply = finance_fixtures()
    manager = reply["gnosis"]["review"][-1]["taskManager"]
    reply["gnosis"]["review"] = [review_row(manager, i, "Kansas", width=2) for i in range(65)]
    run(buttons, bounded, refresh, reply=reply, label="review-bounded")
    raw = snapshots(bounded, "gn")[-1][2]
    assert struct.unpack_from("<H", raw, raw.index(KANSAS.encode()) + 248)[0] == 0xc041
    assert sum(org == 1 and entry >= 11 for org, entry in detail_records(raw)) == 6
    print("PASS review scoping, offline drilldown and focus, v9 upgrade, bounded counts, and refresh retention",
          flush=True)


def exercise_review_refresh_focus(buttons, root):
    extras = [(chain, org_record(hx(i, 32), f"A community {i}", migrated=False))
              for chain, numbers in (("arb", range(30, 35)), ("gnosis", range(40, 44))) for i in numbers]
    seed = root / "seed"
    run(buttons, seed, f"{SELECT_BUTTON};{REFRESH_BUTTON};6900:QUIT",
        reply=fixtures(extras=extras), label="crowded-review-seed")
    work = root / "refresh"
    state = work / "fs_/.crosspoint"
    state.mkdir(parents=True, exist_ok=True)
    for chain in ("ar", "gn"):
        # A v9 snapshot has review counts without the task details, so Review offers Refresh.
        older_detail_slot(state / f"poa_dashboard_v6_{chain}", snapshots(seed, chain)[-1][2], 9)

    to_review = ["RIGHT"] * 4 + ["ENTER"] + ["RIGHT"] * 11 + ["ENTER", "RIGHT", "ENTER"]
    navigation = ";".join(f"{2100 + i * 275}:{button}" for i, button in enumerate(to_review))
    reply = fixtures(advance=1, include_park=False)
    reply["gnosis"]["review"] = []
    log = run(buttons, work, f"{SELECT_BUTTON};{navigation};7500:ENTER;8200:ENTER;11100:ENTER;"
              "11600:BACK;12100:BACK;12600:ENTER;13300:QUIT", reply=reply, label="cleared-review-focus")
    require(log, "Dashboard page 3", "Dashboard page 12 (chain 1, org 5",
            "Kansas Blockchain: votes=0 review=0 tasks=0", "Dashboard back to page 3 focus 1",
            "Dashboard page 6 (chain 1, org 0")
    assert log.count("Entering activity: WifiSelection") == 1, log
    assert [name for name, _ in requests(work)] == ["arb", "gnosis"]
    print("PASS cleared review has no Refresh action and All Organizations keeps Kansas selected", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--buttons", required=True, type=Path)
    parser.add_argument("--touch", required=True, type=Path)
    parser.add_argument("--work", type=Path, help="Keep fixture logs and SD images in this directory")
    parser.add_argument("--review-only", action="store_true", help="Run only the review and finance integration cases")
    args = parser.parse_args()
    programs = (args.buttons.resolve(), args.touch.resolve())
    def run_suite(root):
        if not args.review_only:
            exercise(*programs, root)
            exercise_work(programs[0], root / "protocol-work")
        exercise_review(*programs, root / "org-review")
        exercise_review_refresh_focus(programs[0], root / "review-refresh-focus")
        exercise_finance(*programs, root / "org-finance")

    if args.work:
        args.work.mkdir(parents=True, exist_ok=True)
        run_suite(args.work.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="crossink-poa-") as directory:
            run_suite(Path(directory))


if __name__ == "__main__":
    main()
