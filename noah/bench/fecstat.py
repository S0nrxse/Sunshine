#!/usr/bin/env python3
"""Per run: FEC-recovered frames vs corrupt (zero_run >= 16) and rejected frames. Usage: fecstat.py SESSION_DIR...
See results/decodefail-20261129.md."""
import csv, json, sys, glob, os
FAIL = ("send_fail", "recv_fail")
print("run | cfg | frames | fec_frames | fec_fail | fec_decerr | fec_zrun | clean_fail | clean_decerr | clean_zrun | rfi | idr | lost")
for d in sorted(sum((glob.glob(s + "/0*") for s in sys.argv[1:]), [])):
    if not os.path.exists(d + "/frames.csv"): continue
    cj = json.load(open(d + "/client.json"))
    rows = [r for r in csv.DictReader(open(d + "/frames.csv")) if r["result"] != "lost"]
    lost = sum(1 for r in csv.DictReader(open(d + "/frames.csv")) if r["result"] == "lost")
    fec = [r for r in rows if int(r.get("fec_shards") or 0) > 0]
    clean = [r for r in rows if int(r.get("fec_shards") or 0) == 0]
    f = lambda rs: sum(r["result"] in FAIL for r in rs)
    e = lambda rs: sum(int(r.get("dec_errs") or 0) > 0 for r in rs)
    z = lambda rs: sum(r["type"] == "P" and int(r.get("zero_run") or -1) >= 16 for r in rs) if rows and "zero_run" in rows[0] else "-"
    cfg = f'{cj.get("codec")} ps{cj.get("packet_size")} rfi={cj.get("rfi_advertised")} mlc={cj.get("mlc_variant")}'
    print(f'{os.path.basename(os.path.dirname(d))}/{os.path.basename(d)} | {cfg} | {len(rows)} | {len(fec)} | {f(fec)} | {e(fec)} | {z(fec)} | {f(clean)} | {e(clean)} | {z(clean)} | {cj["rfi_requests"]} | {cj["idr_requests"]} | {lost}')
