#!/usr/bin/env python3
#
# Copyright (C) 2026 Xiaomi Corporation
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

"""Summarize llm_route_eval results.jsonl / decisions.jsonl.

usage: report.py <out_dir>
"""
import collections
import json
import statistics
import sys

SOURCES = ["default", "profile", "hold", "override", "signals", "judge"]


def load(path):
    with open(path) as f:
        return [json.loads(l) for l in f if l.strip()]


def pct(n, d):
    return f"{100.0 * n / d:5.1f}%" if d else "    -"


def main(out):
    res = load(f"{out}/results.jsonl")
    dec = load(f"{out}/decisions.jsonl")
    order = ["flash", "pro", "routed", "routed_judge"]
    by = collections.defaultdict(list)
    for r in res:
        by[r["strategy"]].append(r)

    print("## Per strategy\n")
    print("| strategy | runs | success | LLM calls/run | pro share | "
          "tokens/run | latency p50 | latency p90 |")
    print("|---|---|---|---|---|---|---|---|")
    for s in order:
        rs = by.get(s)
        if not rs:
            continue
        ok = sum(r["success"] for r in rs)
        calls = [r["calls_flash"] + r["calls_pro"] for r in rs]
        pro = sum(r["calls_pro"] for r in rs)
        toks = [r["prompt_tok_flash"] + r["prompt_tok_pro"]
                + r["compl_tok_flash"] + r["compl_tok_pro"] for r in rs]
        lat = sorted(r["latency_ms"] for r in rs)
        p90 = lat[min(len(lat) - 1, int(0.9 * len(lat)))]
        print(f"| {s} | {len(rs)} | {ok}/{len(rs)} ({pct(ok, len(rs)).strip()})"
              f" | {statistics.mean(calls):.2f} | {pct(pro, sum(calls)).strip()}"
              f" | {statistics.mean(toks):.0f} | {statistics.median(lat)/1000:.1f}s"
              f" | {p90/1000:.1f}s |")

    print("\n## Success by task kind\n")
    kinds = sorted({r["kind"] for r in res})
    print("| strategy | " + " | ".join(kinds) + " |")
    print("|---|" + "---|" * len(kinds))
    for s in order:
        rs = by.get(s)
        if not rs:
            continue
        cells = []
        for k in kinds:
            kr = [r for r in rs if r["kind"] == k]
            cells.append(f"{sum(r['success'] for r in kr)}/{len(kr)}")
        print(f"| {s} | " + " | ".join(cells) + " |")

    print("\n## Failures\n")
    for r in res:
        if not r["success"]:
            print(f"- {r['task']} / {r['strategy']} rep{r['rep']}: "
                  f"{r['fail']} - {r['answer'][:100]!r}")

    print("\n## Routed decision sources (per LLM call)\n")
    for s in ("routed", "routed_judge"):
        ds = [d for d in dec if d["strategy"] == s]
        if not ds:
            continue
        c = collections.Counter(SOURCES[d["source"]] for d in ds
                                if 0 <= d["source"] < len(SOURCES))
        cap = sum(d["capable"] for d in ds)
        print(f"- {s}: {len(ds)} calls, capable {pct(cap, len(ds)).strip()}; "
              + ", ".join(f"{k}={v}" for k, v in c.most_common()))

    print("\n## Per-call latency by backend\n")
    for b, name in ((0, "flash"), (1, "pro")):
        lat = [d["latency_ms"] for d in dec if d["backend"] == b
               and d["http"] == 200]
        if lat:
            print(f"- {name}: {len(lat)} calls, p50 "
                  f"{statistics.median(lat)/1000:.1f}s, mean "
                  f"{statistics.mean(lat)/1000:.1f}s")


if __name__ == "__main__":
    main(sys.argv[1])
