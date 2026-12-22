#!/usr/bin/env python3
r"""Check TB321FU's 8-core EL1 PAC probe log (host only; never touches the tablet).

Expected one line per CPU (cpu 0..7), from a kernel probe that runs on every CPU:

  PAC-PROBE cpu=0 isar1=0x0010000000000000 isar2=0x0000000000000000 keys=0x1f pacia=1 autia=1

- isar1 = ID_AA64ISAR1_EL1, isar2 = ID_AA64ISAR2_EL1 read at EL1 on that CPU.
  FEAT_PAuth requirement (docs/porting/arm64e.md): (APA or API) and (GPA or GPI)
  non-zero in ISAR1, or APA3 and GPA3 non-zero in ISAR2.
  ISAR1: APA[7:4] API[11:8] GPA[27:24] GPI[31:28] (XNU proc_reg.h offsets 4/8/24/28).
  ISAR2: APA3[15:12] GPA3[11:8].
- keys bit mask of the five key-pair write/readback/restore checks that succeeded:
  bit0 APIA, bit1 APIB, bit2 APDA, bit3 APDB, bit4 APGA. Pass when keys=0x1f.
- pacia=1 when PACIA changed the pointer's PAC field; autia=1 when AUTIA restored it
  bit-exactly on that CPU.

Exit code 0 only when all eight CPUs are present once and every check passes.
This is the gate-1 host side of \`arm64e.md\`; the on-device boot must still be run by
the user with \`fastboot -s <serial> boot <img>\` (pure memory, never flash).
"""
import argparse
import json
import re
import sys

LINE = re.compile(
    r"PAC-PROBE\s+cpu=(?P<cpu>\d+)\s+isar1=0x(?P<isar1>[0-9a-fA-F]{16})\s+"
    r"isar2=0x(?P<isar2>[0-9a-fA-F]{16})\s+keys=0x(?P<keys>[0-9a-fA-F]{2})\s+"
    r"pacia=(?P<pacia>[01])\s+autia=(?P<autia>[01])")


def feat_pauth(isar1, isar2):
    apa = (isar1 >> 4) & 0xF
    api = (isar1 >> 8) & 0xF
    gpa = (isar1 >> 24) & 0xF
    gpi = (isar1 >> 28) & 0xF
    apa3 = (isar2 >> 12) & 0xF
    gpa3 = (isar2 >> 8) & 0xF
    first = bool((apa or api) and (gpa or gpi))
    second = bool(apa3 and gpa3)
    return first or second, dict(apa=apa, api=api, gpa=gpa, gpi=gpi, apa3=apa3, gpa3=gpa3)


def parse(text):
    records = {}
    for number, line in enumerate(text.splitlines(), 1):
        match = LINE.search(line)
        if not match:
            continue
        cpu = int(match["cpu"])
        rec = dict(cpu=cpu, isar1=int(match["isar1"], 16), isar2=int(match["isar2"], 16),
                   keys=int(match["keys"], 16), pacia=int(match["pacia"]),
                   autia=int(match["autia"]), line=number)
        if cpu in records:
            prev = records[cpu]
            if all(prev[k] == rec[k] for k in ("isar1", "isar2", "keys", "pacia", "autia")):
                continue  # early kprintf -> console_init replay of identical CPU0 record
            raise ValueError(f"line {number}: conflicting duplicate PAC-PROBE for cpu {cpu}")
        records[cpu] = rec
    return records


def evaluate(records, cpus):
    failures, rows = [], []
    for cpu in range(cpus):
        record = records.get(cpu)
        if record is None:
            failures.append(f"cpu {cpu}: no PAC-PROBE record")
            rows.append(dict(cpu=cpu, present=False, pass_=False))
            continue
        feat, fields = feat_pauth(record["isar1"], record["isar2"])
        keys = record["keys"] == 0x1F
        pacia, autia = record["pacia"] == 1, record["autia"] == 1
        ok = feat and keys and pacia and autia
        if not feat:
            failures.append(f"cpu {cpu}: no FEAT_PAuth in ISAR fields {fields}")
        if not keys:
            failures.append(f"cpu {cpu}: keys=0x{record['keys']:02x}, need 0x1f (five key pairs)")
        if not pacia:
            failures.append(f"cpu {cpu}: PACIA did not change the pointer")
        if not autia:
            failures.append(f"cpu {cpu}: AUTIA did not restore the pointer")
        rows.append(dict(cpu=cpu, present=True, pass_=ok, feat=feat, keys=keys, pacia=pacia, autia=autia,
                         isar1=f"0x{record['isar1']:016x}", isar2=f"0x{record['isar2']:016x}"))
    extra = sorted(set(records) - set(range(cpus)))
    for cpu in extra:
        failures.append(f"cpu {cpu}: unexpected CPU record")
    return not failures, failures, rows


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("path", nargs="?", help="probe log or serial capture (default: stdin)")
    parser.add_argument("--cpus", type=int, default=8, help="CPU count to require (default: 8)")
    parser.add_argument("--json", action="store_true", help="print the result as JSON")
    args = parser.parse_args()
    text = open(args.path, "r", encoding="utf-8", errors="replace").read() if args.path else sys.stdin.read()
    try:
        records = parse(text)
    except ValueError as error:
        print(f"FAIL: {error}")
        return 1
    ok, failures, rows = evaluate(records, args.cpus)
    if args.json:
        print(json.dumps(dict(ok=ok, failures=failures, cpus=rows), indent=2))
    else:
        for row in rows:
            if not row["present"]:
                print(f"cpu {row['cpu']}: MISSING")
            else:
                print(f"cpu {row['cpu']}: {'PASS' if row['pass_'] else 'FAIL'} isar1={row['isar1']} isar2={row['isar2']} "
                      f"feat={row['feat']} keys={row['keys']} pacia={row['pacia']} autia={row['autia']}")
        for failure in failures:
            print("  - " + failure)
        print("PASS: 8-core EL1 PAC" if ok else "FAIL: 8-core EL1 PAC")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
