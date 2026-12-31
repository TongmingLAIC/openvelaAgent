# agent_ui

[English](README.md) | 简体中文

与端侧 Agent（`agent_main`）对话的手表快应用。

- `pages/index`：对话页面。文字和语音通过 `system.watch_agent` 接口（`ask`）发给
  Agent，回复以流式返回；需要手机处理的请求经消息中心流转发
  （`common/scripts/lyra_stream.js`）。
- `pages/skills`：技能列表。
- `pages/agreement`：用户协议与隐私说明；其中的链接是占位地址。

`system.watch_agent` 接口和消息中心由平台提供，不包含在本仓库中。

## 构建

```
npm install
npm run build      # 调试包，输出到 dist/
npm run release    # 签名包，需要 sign/certificate.pem 和 sign/private.pem
```

仓库不包含签名文件。打 release 包时自行准备 `sign/` 目录，不要纳入版本管理。

## 在模拟器上运行

在仓库根目录执行 `CONFIG_WINDOW=y just run`，固件会带上快应用运行时，`.rpk` 和字体写进
模拟器的 `/data`，`platform/` 下的原生 feature 一起编译，开机自动拉起应用。哪些是模拟的、
哪些还缺，见 `platform/README.md`。
