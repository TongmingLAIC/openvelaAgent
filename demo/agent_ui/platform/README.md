# platform

Native quick app features that `demo/agent_ui` imports but openvela does not
ship. They are built into the firmware only with the quick app runtime
(`CONFIG_QUICKAPP`), see `CMakeLists.txt`.

| Feature | What it does |
|---|---|
| `system.watch_agent` (`watch_agent_impl.cpp`, `jidl/watch_agent.jidl`) | `ask({query, success, fail})` opens a WebSocket to `agent_main` on `CONFIG_AGENT_MAIN_WS_PORT`, sends `{"type":"message","content":...,"chat_id":"quickapp-ui"}` and resolves `success({reply})` with the final reply. A turn on that socket is a few working phrases ("正在思考中..." ...) followed by one complete reply with no end marker, so the client drops the known phrases and finishes after a short silence. `fail` gets code 204 on timeout. The exchange runs on its own thread and the callbacks run on the feature loop through a `uv_async`. |
| `system.internal.messagecenter` (`messagecenter_impl.cpp`, `jidl/messagecenter.jidl`) | `publish/subscribe/unsubscribe` form a topic bus inside the app. It also plays the phone side of the Lyra protocol used by `src/common/scripts/lyra_stream.js`: `phone_agent_device_query` is answered with `device_found` (`deviceId: "emulated-phone"`), CONNECT/HEARTBEAT/CLOSE on `phone_agent_lyra_emulated-phone` get ACK frames on the watch's own topic. DATA frames carry `PhoneAgentProtocol` audio (`ASR_AUDIO_START/CHUNK/END/CANCEL`); the PCM is fed to `agent_main`'s streaming ASR (`voice_asr_stream_*`, needs `CONFIG_MEDIA` and a configured ASR backend) and the result goes back as an `ASR_FINAL` DATA frame, or `ASR_ERROR` when no backend is available. Replies are sent from a one-shot timer or a `uv_async` so a listener never runs inside the `publish()` that triggered it. |
| `system.record` (`record_impl.cpp`, `jidl/record.jidl`) | The demo's `@system.record` streams frames through `onframerecorded`, which differs from the file based recorder in openvela's media framework (and the two would collide on the feature name, so `CONFIG_MEDIA` stays off). This implementation drives `/dev/audio/pcm0c` directly with the buffer-queue protocol nxrecorder uses (`AUDIOIOC_CONFIGURE` for 16 kHz mono PCM16, `ALLOCBUFFER`/`ENQUEUEBUFFER`, `START`, filled buffers collected through the device message queue). A thread reads the queue and a `uv_async` delivers `onframerecorded({frameBuffer, isLastFrame})` on the feature loop; `stop()`, the duration and page teardown all end with an empty last frame. |
| `system.brightness` (`brightness_shim.cpp`, upstream `frameworks/runtimes/feature/modules/jidl/brightness.jidl`) | Answers every method with fixed defaults. The upstream implementation needs `SYSTEM_BRIGHTNESS_SERVICE` and crashes without it, while the demo calls `setKeepScreenOn()` before anything else on its chat page. Keep `CONFIG_FEATURE_SYSTEM_BRIGHTNESS` off or the two implementations collide. |

Known limits: frames only flow when the emulator has a working host audio
backend (`-allow-host-audio` with a live PulseAudio/PipeWire source); without
one `start()` succeeds, no buffer ever completes and the demo ends on its
ASR timeout. Transcription additionally needs `agent_main`'s ASR backend to
be configured (Volcengine credentials); otherwise the session answers
`ASR_ERROR` and the page shows "识别失败".
