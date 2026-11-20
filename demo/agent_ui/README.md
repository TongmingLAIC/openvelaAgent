# agent_ui

English | [简体中文](README.zh-CN.md)

A watch quick app that talks to the on-device agent (`agent_main`).

- `pages/index`: chat page. Text and speech go to the agent through the
  `system.watch_agent` feature (`ask`), with streamed replies; phone-side
  requests go over the message center stream (`common/scripts/lyra_stream.js`).
- `pages/skills`: skill list.
- `pages/agreement`: terms and privacy notice; the links are placeholders.

The `system.watch_agent` feature and the message center are provided by the
platform; they are not part of this repository.

## Build

```
npm install
npm run build      # debug package in dist/
npm run release    # signed package; needs sign/certificate.pem and sign/private.pem
```

No signing files are included. Create your own `sign/` for release builds
and keep it out of version control.
