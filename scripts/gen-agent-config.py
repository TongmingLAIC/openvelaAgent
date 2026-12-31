#!/usr/bin/env python3
"""Turn build/llm.conf into the agent's config.json (AGENT_CONFIG_FILE).

build/llm.conf is two lines, `provider = <preset>` and `key = <api key>`, with
the presets the agent's `router_set` command accepts. The output mirrors what
`router_set <preset> <key>` persists (llm_router_set_backend in
agent_main/src/llm/llm_compat.c): a flat JSON object whose values are strings,
with the backend stored as a JSON string under llm_backend_0. The emulator then
boots with a working LLM backend. The key is never printed.

Usage: gen-agent-config.py <llm.conf> <out.json> [<existing-config.json>]

When an existing config is given, its other keys are kept and only the backend
slot and router profile written here are replaced.
"""
import json
import os
import sys

# Same table as g_router_presets in agent_main/src/channels/debug/cmd_llm.c
PRESETS = {
    "deepseek": ("api.deepseek.com", "/chat/completions", "deepseek-chat", 1),
    "kimi": ("api.moonshot.cn", "/v1/chat/completions", "kimi-k2.5", 2),
    "qwen": ("dashscope.aliyuncs.com", "/compatible-mode/v1/chat/completions", "qwen-turbo", 1),
    "glm": ("open.bigmodel.cn", "/api/paas/v4/chat/completions", "glm-4-flash", 1),
    "openai": ("api.openai.com", "/v1/chat/completions", "gpt-4o", 3),
    "claude": ("api.anthropic.com", "/v1/messages", "claude-sonnet-4-20250514", 3),
    "mimo": ("api.xiaomimimo.com", "/v1/chat/completions", "mimo-v2-flash", 1),
    "openrouter": ("openrouter.ai", "/api/v1/chat/completions", "openrouter/hunter-alpha", 2),
}


def read_conf(path):
    values = {}
    with open(path, encoding="utf-8") as fp:
        for line in fp:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            key, value = line.split("=", 1)
            values[key.strip()] = value.strip().strip('"').strip("'")
    return values


def main(argv):
    if len(argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    conf = read_conf(argv[0])
    provider = conf.get("provider", "")
    api_key = conf.get("key", "")
    if provider not in PRESETS:
        print(f"[agent-config] unknown provider '{provider}' in {argv[0]}; "
              f"expected one of: {', '.join(PRESETS)}", file=sys.stderr)
        return 1
    if not api_key:
        print(f"[agent-config] missing key in {argv[0]}", file=sys.stderr)
        return 1

    host, path, model, cost_tier = PRESETS[provider]
    backend = {
        "host": host,
        "path": path,
        "port": "443",
        "api_key": api_key,
        "model": model,
        "priority": 0,
        "cost_tier": cost_tier,
        "tier": 0,
    }
    config = {}
    if len(argv) > 2 and os.path.exists(argv[2]):
        with open(argv[2], encoding="utf-8") as fp:
            try:
                loaded = json.load(fp)
                if isinstance(loaded, dict):
                    config = loaded
            except ValueError:
                pass
    config["llm_backend_0"] = json.dumps(backend, separators=(",", ":"))
    config.setdefault("llm_router_profile", "auto")

    out_dir = os.path.dirname(os.path.abspath(argv[1]))
    os.makedirs(out_dir, exist_ok=True)
    with open(argv[1], "w", encoding="utf-8") as fp:
        json.dump(config, fp, separators=(",", ":"))
    print(f"[agent-config] llm backend: {provider} ({host}, {model})")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
