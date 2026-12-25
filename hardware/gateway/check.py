"""Read-only check of this LCEDA Pro 4.1 PCB against the reviewed pin map."""
import csv
import json
from pathlib import Path
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parent
EVT = ROOT / "evt"


def check(ok, msg):
    if not ok:
        raise ValueError(msg)


def rows(name):
    with (EVT / name).open(encoding="utf-16", newline="") as file:
        return list(csv.DictReader(file, delimiter="\t"))


def main():
    expected = json.loads((ROOT / "pins.json").read_text())
    refs, pads = {}, {}
    pcb = False
    for line in (ROOT / "SL-GW-A/pcb/PCB1.epcb2").read_text().splitlines():
        head, sep, data = line.partition("||")
        if not sep:
            continue
        h = json.loads(head)
        kind = h["type"]
        if kind == "DOCHEAD":
            pcb = json.loads(data.rstrip("|"))["docType"] == "PCB"
        if not pcb or kind not in ("ATTR", "PAD_NET"):
            continue
        obj = json.loads(data.rstrip("|"))
        if kind == "ATTR" and obj.get("key") == "Designator":
            refs[obj["parentId"]] = obj["value"]
        if kind == "PAD_NET":
            _, parent, number, _ = json.loads(h["id"])
            check((parent, number) not in pads, "duplicate pad")
            pads[parent, number] = obj["padNet"]
    check(len(refs) == len(expected) and set(refs.values()) == set(expected), "PCB references")
    actual = {(refs[k], number): net for (k, number), net in pads.items()}
    active = {(ref, pin): net for ref, pins in expected.items() for pin, net in pins.items()}
    check(len(actual) == 88, "unexpected pad count")
    for ref, pin in sorted(set(actual) | set(active)):
        net = actual.get((ref, pin))
        check(net == active.get((ref, pin), ""), f"{ref}.{pin} mismatch: {net!r}")
    parts = []
    for row in rows("BOM.csv"):
        names = row["Designator"].split(",")
        check(len(names) == int(row["Quantity"]), "BOM quantity")
        parts.extend(names)
    check(sorted(parts) == sorted(expected), "BOM references")
    placement = rows("Placement.csv")
    check(sorted(row["Designator"] for row in placement) == sorted(expected), "placement references")
    for row in placement:
        ref = row["Designator"]
        check(sum(r == ref for r, _ in actual) == int(row["Pins"]), f"{ref} pin count")
    with ZipFile(EVT / "SL-GW-A-EVT.zip") as gerber:
        check(gerber.namelist() and gerber.testzip() is None, "Gerber archive CRC")
    print(f"OK: {len(parts)} parts, {len(pads)} pads ({len(active)} connected), BOM, placement, Gerber CRC")


if __name__ == "__main__":
    main()
