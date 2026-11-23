# llm_route 路由评测

[English](README.md) | 简体中文

主机上的评测程序：用一个最小的工具调用 Agent 循环和模拟工具驱动真实的
`llm_route` 组件，对比四种策略：

| 策略 | 行为 |
|---|---|
| `flash` | 始终使用后端 0（高效档） |
| `pro` | 始终使用后端 1（强能力档） |
| `routed` | 每次调用前执行 `llm_route_decide()`，关闭 judge |
| `routed_judge` | 同上，打开 judge（由高效档后端做判断） |

工具结果分类和路由信号采用与 agent_main 的 `agent_loop.c` 相同的规则。每个任务按
最终回答中是否包含预期子串来判定；动作类任务还检查模拟状态（例如闹钟是否设置）。

```
./build.sh /tmp/lre
MIMO_API_KEY=... /tmp/lre/llm_route_eval run tasks.json out [strategies] [reps] [task_ids]
python3 report.py out
/tmp/lre/llm_route_eval replay out/decisions.jsonl
```

`replay` 不联网，只把 `routed` 运行中记录的路由决策放到一组阈值和 hold 参数下重算，
用来看每种策略会以多高的比例选择强能力档；这些反事实运行的实际结果未知。

任务集：`tasks.json`（11 个：闲聊、单工具、错误恢复、多步）和
`tasks_hard.json`（7 个：多步推理链）。
