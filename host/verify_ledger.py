#!/usr/bin/env python3
"""Independent verifier for the BhukampaNet SHA-256 hash-chained ledger.

    python3 host/verify_ledger.py <ledger.json> [--quiet] [--json]

The input is the document produced by `bhukampa_ctl ledger` (or the "ledger" object
inside a bridged "hello" line, or {"ledger": {...}} from the bridge server).

Every entry's hash is recomputed here with Python's hashlib, NOT with the C code
that wrote it, so a PASS cross-verifies the C11 SHA-256 implementation as well as
the chain:

    hash = SHA256( prev_hash_hex[64 ASCII bytes]
                || seq_no     (uint64 little-endian)
                || ts_ns      (uint64 little-endian)
                || event_code (uint32 little-endian)
                || summary    (UTF-8 bytes, no NUL) )

Rules checked: every entry hash matches; seq_no is consecutive; every retained
entry's prev_hash equals the previous entry's hash; entry 0 chains from 64 '0'
characters. The ledger is a 128-entry ring: once it has wrapped, the oldest
retained entry's prev_hash points at an entry that no longer exists, so it is an
unverifiable ANCHOR (reported, not a failure) while its own hash is still checked.

Exit status: 0 PASS, 3 FAIL (tampering or corruption), 2 usage / unreadable input.
"""
import hashlib
import json
import struct
import sys

GENESIS = "0" * 64
HEX = set("0123456789abcdef")


def entry_hash(prev_hash, seq_no, ts_ns, event_code, summary):
    h = hashlib.sha256()
    h.update(prev_hash.encode("ascii"))
    h.update(struct.pack("<Q", seq_no))
    h.update(struct.pack("<Q", ts_ns))
    h.update(struct.pack("<I", event_code))
    h.update(summary.encode("utf-8"))
    return h.hexdigest()


def _is_hash(s):
    return isinstance(s, str) and len(s) == 64 and set(s) <= HEX


def extract_ledger(doc):
    """Accept a ledger document, a hello line, or a wrapper holding one."""
    if isinstance(doc, dict):
        if "entries" in doc:
            return doc
        if isinstance(doc.get("ledger"), dict):
            return extract_ledger(doc["ledger"])
    raise ValueError("no ledger document found (expected an object with an 'entries' array)")


def verify(doc):
    """Return a result dict; result['valid'] is the verdict."""
    ledger = extract_ledger(doc)
    entries = ledger["entries"]
    problems = []
    result = {"valid": False, "checked_entries": 0, "head_hash": None, "anchored_at_genesis": False,
              "first_seq_no": None, "last_seq_no": None, "problems": problems}
    if not isinstance(entries, list):
        problems.append("'entries' is not a list")
        return result

    prev = None
    for pos, e in enumerate(entries, start=1):
        try:
            seq, ts, code = int(e["seq_no"]), int(e["ts_ns"]), int(e["event_code"])
            summary, ph, hh = e["summary"], e["prev_hash"], e["hash"]
        except (KeyError, TypeError, ValueError) as err:
            problems.append("entry %d: malformed (%s)" % (pos, err))
            break
        if not (isinstance(summary, str) and _is_hash(ph) and _is_hash(hh)):
            problems.append("entry %d (seq %d): bad field types / hash format" % (pos, seq))
            break
        if not (0 <= seq < 2 ** 64 and 0 <= ts < 2 ** 64 and 0 <= code < 2 ** 32):
            problems.append("entry %d (seq %d): field out of range" % (pos, seq))
            break
        if pos == 1:
            result["first_seq_no"] = seq
            if seq == 0:
                result["anchored_at_genesis"] = True
                if ph != GENESIS:
                    problems.append("entry 1 (seq 0): prev_hash is not the genesis value")
        else:
            if seq != prev["seq"] + 1:
                problems.append("entry %d (seq %d): sequence gap after seq %d" % (pos, seq, prev["seq"]))
            if ph != prev["hash"]:
                problems.append("entry %d (seq %d): prev_hash does not match the previous entry's hash" % (pos, seq))
        calc = entry_hash(ph, seq, ts, code, summary)
        if calc != hh:
            problems.append("entry %d (seq %d): HASH MISMATCH (stored %s..., recomputed %s...)" %
                            (pos, seq, hh[:12], calc[:12]))
        result["checked_entries"] = pos
        prev = {"seq": seq, "hash": hh}
        result["last_seq_no"] = seq
        result["head_hash"] = hh

    declared = ledger.get("count")
    if isinstance(declared, int) and declared != len(entries):
        problems.append("declared count %d does not match %d entries" % (declared, len(entries)))
    result["valid"] = not problems
    return result


def main(argv):
    args = [a for a in argv[1:] if not a.startswith("--")]
    flags = {a for a in argv[1:] if a.startswith("--")}
    if len(args) != 1 or not flags <= {"--quiet", "--json"}:
        print(__doc__.split("\n\n")[0], file=sys.stderr)
        print("usage: verify_ledger.py <ledger.json> [--quiet] [--json]", file=sys.stderr)
        return 2
    try:
        with open(args[0], "r", encoding="utf-8") as f:
            doc = json.load(f)
        res = verify(doc)
    except (OSError, ValueError) as err:
        print("verify_ledger: cannot read ledger: %s" % err, file=sys.stderr)
        return 2

    if "--json" in flags:
        print(json.dumps(res, indent=2))
    elif not "--quiet" in flags:
        if res["valid"]:
            anchor = "genesis" if res["anchored_at_genesis"] else "ring anchor (older entries overwritten)"
            print("PASS: %d entries verified (seq %s..%s), chain anchored at %s" %
                  (res["checked_entries"], res["first_seq_no"], res["last_seq_no"], anchor))
            print("head hash: %s" % res["head_hash"])
        else:
            print("FAIL: ledger is NOT intact")
            for p in res["problems"]:
                print("  - " + p)
    return 0 if res["valid"] else 3


if __name__ == "__main__":
    sys.exit(main(sys.argv))
