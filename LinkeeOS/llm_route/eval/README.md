# llm_route routing evaluation

English | [简体中文](README.zh-CN.md)

Host harness that drives the real `llm_route` component through a minimal
tool-calling agent loop with mock tools, under four strategies:

| strategy | behaviour |
|---|---|
| `flash` | always backend 0 (efficient tier) |
| `pro` | always backend 1 (capable tier) |
| `routed` | `llm_route_decide()` before every call, judge off |
| `routed_judge` | same, judge on (efficient backend judges) |

Tool-result classification and routing signals are the same rules as
agent_main's `agent_loop.c`. Each task is judged by expected substrings in
the final answer and, for actions, by mock state (e.g. the alarm set).

```
./build.sh /tmp/lre
MIMO_API_KEY=... /tmp/lre/llm_route_eval run tasks.json out [strategies] [reps] [task_ids]
python3 report.py out
/tmp/lre/llm_route_eval replay out/decisions.jsonl
```

`replay` re-runs only the routing decisions recorded for `routed` runs
under a grid of thresholds and holds, without network. It shows how often
each policy would pick the capable tier; outcomes of those counterfactual
runs are unknown.

Tasks: `tasks.json` (11: chat, single tool, error recovery, multi-step)
and `tasks_hard.json` (7: multi-step reasoning chains).
