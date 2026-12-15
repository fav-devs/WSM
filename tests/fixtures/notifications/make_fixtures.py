#!/usr/bin/env python3
"""Generates the usernoted record fixtures used by tests/guest/test_notify.c.

The blobs mirror the record.data format of usernoted's database as documented by forensic
write-ups of macOS 13-15 (top-level dict: app, date, req{titl, subt, body, iden, thre, cate},
uuid, styl ...). The exact macOS 26 layout must be confirmed in the guest with
`wsm_notify dump` (see docs/guest-notifications.md); the decoder is tolerant on purpose, and a
keyed-archive variant is covered in case a release switches to NSKeyedArchiver.

Run from anywhere: python3 make_fixtures.py   (rewrites the .bplist and .expected files here)
The output is deterministic, so a diff after regeneration means the generator changed.
"""
import datetime
import json
import os
import plistlib
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MAC_EPOCH = datetime.datetime(2001, 1, 1, tzinfo=datetime.timezone.utc)


def mac_time(iso):
    t = datetime.datetime.strptime(iso, "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=datetime.timezone.utc)
    return (t - MAC_EPOCH).total_seconds()


def fixtures():
    out = {}
    # 1. The common case (Sequoia-style plain dict).
    out["plain_message"] = (
        {
            "app": "com.apple.MobileSMS",
            "date": mac_time("2026-12-09T10:15:30Z"),
            "req": {
                "titl": "Alex",
                "subt": "Project chat",
                "body": "Are we still on for 3pm?\nBring the slides.",
                "iden": "B1C2D3E4-0000-4000-8000-000000000001",
                "thre": "chat-42",
                "cate": "MessageExtension",
            },
            "uuid": bytes(range(16)),
            "styl": 1,
            "srce": "com.apple.MobileSMS",
        },
        {"bundle": "com.apple.MobileSMS", "title": "Alex", "subtitle": "Project chat",
         "body": "Are we still on for 3pm?\nBring the slides.", "time_iso": "2026-12-09T10:15:30Z"},
    )
    # 2. Non-ASCII text: plistlib stores it as UTF-16BE (astral emoji = surrogate pair).
    out["utf16_emoji"] = (
        {
            "app": "com.example.chat",
            "date": datetime.datetime(2026, 12, 9, 11, 0, 0),   # stored as a bplist date object
            "req": {"titl": "Zoë – café ☕", "body": "Party 🎉 tonight, “quoted” \\ back\\slash"},
        },
        {"bundle": "com.example.chat", "title": "Zoë – café ☕", "subtitle": "",
         "body": "Party 🎉 tonight, “quoted” \\ back\\slash", "time_iso": "2026-12-09T11:00:00Z"},
    )
    # 3. Fields at the top level, long names, no date (the tap falls back to "now").
    out["flat_no_date"] = (
        {"bundle": "com.apple.reminders", "title": "Pay rent", "message": "Due today"},
        {"bundle": "com.apple.reminders", "title": "Pay rent", "subtitle": "", "body": "Due today", "time_iso": None},
    )
    # 4. NSKeyedArchiver form (in case a release archives the request object).
    objects = [
        "$null",
        {"$class": plistlib.UID(7), "NS.keys": [plistlib.UID(2), plistlib.UID(3), plistlib.UID(4)],
         "NS.objects": [plistlib.UID(5), plistlib.UID(6), plistlib.UID(8)]},
        "app", "req", "date",
        "com.apple.iCal",
        {"$class": plistlib.UID(7), "NS.keys": [plistlib.UID(9), plistlib.UID(10)],
         "NS.objects": [plistlib.UID(11), plistlib.UID(12)]},
        {"$classname": "NSDictionary", "$classes": ["NSDictionary", "NSObject"]},
        {"$class": plistlib.UID(13), "NS.time": mac_time("2026-12-09T12:30:00Z")},
        "titl", "body",
        "Standup", {"$class": plistlib.UID(14), "NS.string": "in 10 minutes"},
        {"$classname": "NSDate", "$classes": ["NSDate", "NSObject"]},
        {"$classname": "NSMutableString", "$classes": ["NSMutableString", "NSString", "NSObject"]},
    ]
    out["keyed_archive"] = (
        {"$version": 100000, "$archiver": "NSKeyedArchiver", "$top": {"root": plistlib.UID(1)}, "$objects": objects},
        {"bundle": "com.apple.iCal", "title": "Standup", "subtitle": "", "body": "in 10 minutes",
         "time_iso": "2026-12-09T12:30:00Z"},
    )
    return out


def main():
    for name, (obj, expected) in fixtures().items():
        with open(os.path.join(HERE, name + ".bplist"), "wb") as f:
            f.write(plistlib.dumps(obj, fmt=plistlib.FMT_BINARY, sort_keys=True))
        with open(os.path.join(HERE, name + ".expected.json"), "w", encoding="utf-8") as f:
            json.dump(expected, f, ensure_ascii=False, indent=1, sort_keys=True)
            f.write("\n")
    # A truncated blob: the decoder must refuse it without crashing.
    good = open(os.path.join(HERE, "plain_message.bplist"), "rb").read()
    with open(os.path.join(HERE, "corrupt_truncated.bplist"), "wb") as f:
        f.write(good[: len(good) // 2])
    return 0


if __name__ == "__main__":
    sys.exit(main())
