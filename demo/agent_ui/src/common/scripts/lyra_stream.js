/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/**
 * PubSub StreamClient — JS 实现
 *
 * 基于 messagecenter (天琴 PubSub) 实现统一 Stream SDK 的 Client 端。
 * 在无连接语义的 PubSub 之上构建虚拟流式连接层，提供：
 *   - 设备发现 (phone_agent_device_query / phone_agent_device_found)
 *   - 连接握手 (connect / connect_ack / connect_reject)
 *   - 业务数据收发 (stream_data)，带 seq 排序
 *   - 心跳保活 (heartbeat / heartbeat_ack)
 *   - 优雅关闭 (close / close_ack)
 *
 * Topic 规则：
 *   - 设备发现: pub "phone_agent_device_query" → 收 "phone_agent_device_found"
 *   - 数据传输: Client sub "phone_agent_lyra_{clientDeviceId}", pub 到 "phone_agent_lyra_{serverDeviceId}"
 *
 * 用法：
 *   import LyraStreamClient from './lyra_stream'
 *   const client = new LyraStreamClient()
 *   client.setListener({ onConnected, onDataReceived, onDisconnected, onConnectFailed })
 *   client.connect(myDeviceId)
 */

import messagecenter from '@system.internal.messagecenter'

// ── 固定 topic ──
const TOPIC_DEVICE_QUERY = 'phone_agent_device_query'
const TOPIC_DEVICE_FOUND = 'phone_agent_device_found'
const TOPIC_STREAM_PREFIX = 'phone_agent_lyra_'

// ── 帧类型 ──
const FrameType = {
  DEVICE_QUERY: 'device_query',
  DEVICE_FOUND: 'device_found',
  CONNECT: 'stream_connect',
  CONNECT_ACK: 'stream_connect_ack',
  CONNECT_REJECT: 'stream_connect_reject',
  DATA: 'stream_data',
  HEARTBEAT: 'stream_heartbeat',
  HEARTBEAT_ACK: 'stream_heartbeat_ack',
  CLOSE: 'stream_close',
  CLOSE_ACK: 'stream_close_ack',
}

// ── 帧类型码 (basedata, 单字节) ──
const FrameTypeCode = {
  CODE_DEVICE_QUERY: 0x10,
  CODE_DEVICE_FOUND: 0x11,
  CODE_CONNECT: 0x01,
  CODE_CONNECT_ACK: 0x02,
  CODE_CONNECT_REJECT: 0x03,
  CODE_DATA: 0x04,
  CODE_HEARTBEAT: 0x05,
  CODE_HEARTBEAT_ACK: 0x06,
  CODE_CLOSE: 0x07,
  CODE_CLOSE_ACK: 0x08,
}

// ── 连接状态 ──
const ConnectionState = {
  IDLE: 'IDLE',
  DISCOVERING: 'DISCOVERING',
  CONNECTING: 'CONNECTING',
  CONNECTED: 'CONNECTED',
  CLOSING: 'CLOSING',
  CLOSED: 'CLOSED',
}

// ── 默认配置 ──
const DEFAULT_CONFIG = {
  discoveryRetryIntervalMs: 3000,
  discoveryMaxRetries: 10,
  connectTimeoutMs: 10000,
  heartbeatIntervalMs: 15000,
  maxMissedHeartbeats: 3,
  closeAckTimeoutMs: 3000,
  maxSeqGap: 16,
}

// ── UTF-8 编解码 ──

function encodeUTF8(str) {
  const bytes = []
  for (let i = 0; i < str.length; i++) {
    const code = str.charCodeAt(i)
    if (code < 0x80) {
      bytes.push(code)
    } else if (code < 0x800) {
      bytes.push(0xc0 | (code >> 6), 0x80 | (code & 0x3f))
    } else {
      bytes.push(0xe0 | (code >> 12), 0x80 | ((code >> 6) & 0x3f), 0x80 | (code & 0x3f))
    }
  }
  return bytes
}

function decodeUTF8(buf) {
  const bytes = new Uint8Array(buf)
  let str = ''
  let i = 0
  while (i < bytes.length) {
    const b = bytes[i]
    if (b < 0x80) {
      str += String.fromCharCode(b)
      i++
    } else if ((b & 0xe0) === 0xc0) {
      str += String.fromCharCode(((b & 0x1f) << 6) | (bytes[i + 1] & 0x3f))
      i += 2
    } else {
      str += String.fromCharCode(((b & 0x0f) << 12) | ((bytes[i + 1] & 0x3f) << 6) | (bytes[i + 2] & 0x3f))
      i += 3
    }
  }
  return str
}

function shortUUID() {
  const chars = 'abcdef0123456789'
  let id = ''
  for (let i = 0; i < 8; i++) {
    id += chars.charAt(Math.floor(Math.random() * chars.length))
  }
  return id
}

// ── 二进制工具 ──

function u32ToBytes(v) {
  return [(v >>> 24) & 0xff, (v >>> 16) & 0xff, (v >>> 8) & 0xff, v & 0xff]
}

function u64ToBytes(v) {
  const hi = Math.floor(v / 0x100000000)
  const lo = v >>> 0
  return [
    (hi >>> 24) & 0xff, (hi >>> 16) & 0xff, (hi >>> 8) & 0xff, hi & 0xff,
    (lo >>> 24) & 0xff, (lo >>> 16) & 0xff, (lo >>> 8) & 0xff, lo & 0xff,
  ]
}

function readU32(bytes, offset) {
  return (((bytes[offset] << 24) | (bytes[offset+1] << 16) | (bytes[offset+2] << 8) | bytes[offset+3]) >>> 0)
}

function readU64(bytes, offset) {
  return readU32(bytes, offset) * 0x100000000 + readU32(bytes, offset + 4)
}

function connIdToBytes(connId) {
  const v = parseInt(connId, 16) >>> 0
  return u32ToBytes(v)
}

function bytesToConnId(bytes, offset) {
  return (
    ('0' + bytes[offset  ].toString(16)).slice(-2) +
    ('0' + bytes[offset+1].toString(16)).slice(-2) +
    ('0' + bytes[offset+2].toString(16)).slice(-2) +
    ('0' + bytes[offset+3].toString(16)).slice(-2)
  )
}

// str8: [U8 len][UTF-8 bytes]，len=0 表示 null
function encodeStr8(str) {
  if (!str) return [0]
  const encoded = encodeUTF8(str)
  return [encoded.length, ...encoded]
}

function decodeStr8(bytes, offset) {
  const len = bytes[offset]
  if (len === 0) return [null, 1]
  return [decodeUTF8(bytes.buffer.slice(offset + 1, offset + 1 + len)), 1 + len]
}

// payload: [U16 len][bytes]
function encodePayloadBytes(payload) {
  if (!payload || payload.length === 0) return [0, 0]
  const len = payload.length
  return [(len >>> 8) & 0xff, len & 0xff, ...payload]
}

function decodePayloadBytes(bytes, offset) {
  const len = (bytes[offset] << 8) | bytes[offset + 1]
  if (len === 0) return [null, 2]
  return [bytes.slice(offset + 2, offset + 2 + len), 2 + len]
}

// ── StreamFrame 编解码（二进制版，参考 pubsub-binary-frame-format.md） ──

function encodeFrame(typeCode, fields) {
  const connBytes = fields.connIdBytes || connIdToBytes(fields.connId || '00000000')

  switch (typeCode) {
    case FrameTypeCode.CODE_DATA: {
      // 快速路径：直接用 typed array 操作，避免 JS Array 中转
      const pl = fields.payload instanceof Uint8Array ? fields.payload : null
      const plLen = pl ? pl.length : 0
      const seq = fields.seq || 0
      const buf = new Uint8Array(4 + 4 + 2 + plLen)
      buf[0] = connBytes[0]; buf[1] = connBytes[1]; buf[2] = connBytes[2]; buf[3] = connBytes[3]
      buf[4] = (seq >>> 24) & 0xff; buf[5] = (seq >>> 16) & 0xff
      buf[6] = (seq >>> 8) & 0xff;  buf[7] = seq & 0xff
      buf[8] = (plLen >>> 8) & 0xff; buf[9] = plLen & 0xff
      if (pl) buf.set(pl, 10)
      return { basedata: new Uint8Array([typeCode]).buffer, extenddata: buf.buffer, type: 0 }
    }
    default:
      break
  }

  // 非 DATA 帧走通用路径
  let body = [...connBytes]
  switch (typeCode) {
    case FrameTypeCode.CODE_CONNECT:
      body = body.concat(u32ToBytes(fields.seq || 0))
      body = body.concat(encodeStr8(fields.deviceId))
      break
    case FrameTypeCode.CODE_CONNECT_ACK:
      body = body.concat(u32ToBytes(fields.seq || 0))
      break
    case FrameTypeCode.CODE_CONNECT_REJECT:
    case FrameTypeCode.CODE_CLOSE:
      body = body.concat(encodeStr8(fields.reason))
      break
    case FrameTypeCode.CODE_HEARTBEAT:
    case FrameTypeCode.CODE_HEARTBEAT_ACK:
      body = body.concat(u64ToBytes(fields.ts || 0))
      break
    case FrameTypeCode.CODE_CLOSE_ACK:
      break
  }

  return {
    basedata: new Uint8Array([typeCode]).buffer,
    extenddata: new Uint8Array(body).buffer,
    type: 0,
  }
}

function decodeFrame(data) {
  try {
    const typeCode = new Uint8Array(data.basedata)[0]
    const bytes = new Uint8Array(data.extenddata)
    let offset = 0

    const connId = bytesToConnId(bytes, offset); offset += 4
    const frame = { typeCode, connId }

    switch (typeCode) {
      case FrameTypeCode.CODE_CONNECT: {
        frame.seq = readU32(bytes, offset); offset += 4
        const [deviceId, n] = decodeStr8(bytes, offset); offset += n
        frame.deviceId = deviceId
        break
      }
      case FrameTypeCode.CODE_CONNECT_ACK:
        frame.seq = readU32(bytes, offset); offset += 4
        break
      case FrameTypeCode.CODE_CONNECT_REJECT:
      case FrameTypeCode.CODE_CLOSE: {
        const [reason, n] = decodeStr8(bytes, offset); offset += n
        frame.reason = reason
        break
      }
      case FrameTypeCode.CODE_DATA: {
        frame.seq = readU32(bytes, offset); offset += 4
        const [payload, n] = decodePayloadBytes(bytes, offset); offset += n
        frame.payload = payload  // Uint8Array，交给应用层解析
        break
      }
      case FrameTypeCode.CODE_HEARTBEAT:
      case FrameTypeCode.CODE_HEARTBEAT_ACK:
        frame.ts = readU64(bytes, offset); offset += 8
        break
      case FrameTypeCode.CODE_CLOSE_ACK:
        break
    }

    return frame
  } catch (e) {
    console.error('[LyraStream] decodeFrame error', e)
    return null
  }
}

// ── PhoneAgentProtocol（应用层二进制编码，参考 phone_agent-binary-protocol.md） ──

const PhoneAgentType = {
  ASR_AUDIO_CHUNK:  0x01,
  ASR_AUDIO_END:    0x02,
  ASR_CANCEL:       0x03,
  AGENT_QUERY:      0x04,
  ASR_AUDIO_START:  0x05,
  AGENT_CANCEL:     0x06,
  ASR_PARTIAL:      0x10,
  ASR_SENTENCE:     0x11,
  ASR_FINAL:        0x12,
  ASR_ERROR:        0x13,
  AGENT_DELTA:      0x14,
  AGENT_COMPLETE:   0x15,
  AGENT_ERROR:      0x16,
  ERROR:            0x17,
}

const PhoneAgentProtocol = {
  encode(msg) {
    switch (msg.type) {
      case PhoneAgentType.ASR_AUDIO_CHUNK: {
        const audio = msg.audio  // Uint8Array，原始 PCM，无需 base64
        const len = audio.length
        const buf = new Uint8Array(3 + len)
        buf[0] = PhoneAgentType.ASR_AUDIO_CHUNK
        buf[1] = (len >>> 8) & 0xff
        buf[2] = len & 0xff
        buf.set(audio, 3)
        return buf
      }
      case PhoneAgentType.ASR_AUDIO_END:
        return new Uint8Array([PhoneAgentType.ASR_AUDIO_END])
      case PhoneAgentType.ASR_CANCEL:
        return new Uint8Array([PhoneAgentType.ASR_CANCEL])
      case PhoneAgentType.AGENT_CANCEL:
        return new Uint8Array([PhoneAgentType.AGENT_CANCEL])
      case PhoneAgentType.ASR_AUDIO_START: {
        const encBytes = new Uint8Array(encodeUTF8(msg.encoding || 'pcm'))
        const audio = msg.audio instanceof Uint8Array ? msg.audio : null
        const audioLen = audio ? audio.length : 0
        const buf = new Uint8Array(1 + 4 + 1 + 1 + 1 + encBytes.length + 2 + audioLen)
        let o = 0
        buf[o++] = PhoneAgentType.ASR_AUDIO_START
        const sr = msg.sampleRate || 16000
        buf[o++] = (sr >>> 24) & 0xff; buf[o++] = (sr >>> 16) & 0xff
        buf[o++] = (sr >>> 8) & 0xff;  buf[o++] = sr & 0xff
        buf[o++] = msg.channels || 1
        buf[o++] = msg.bitDepth || 16
        buf[o++] = encBytes.length
        buf.set(encBytes, o); o += encBytes.length
        buf[o++] = (audioLen >>> 8) & 0xff; buf[o++] = audioLen & 0xff
        if (audio) buf.set(audio, o)
        return buf
      }
      case PhoneAgentType.AGENT_QUERY: {
        const tb = new Uint8Array(encodeUTF8(msg.text))
        const buf = new Uint8Array(3 + tb.length)
        buf[0] = PhoneAgentType.AGENT_QUERY
        buf[1] = (tb.length >>> 8) & 0xff
        buf[2] = tb.length & 0xff
        buf.set(tb, 3)
        return buf
      }
      default:
        console.log('[PhoneAgentProtocol] encode: unknown type ' + msg.type)
        return null
    }
  },

  decode(payload) {
    try {
      const bytes = payload instanceof Uint8Array ? payload : new Uint8Array(payload)
      const type = bytes[0]
      let offset = 1

      const readU16Str = () => {
        const len = (bytes[offset] << 8) | bytes[offset + 1]
        offset += 2
        if (len === 0) return ''
        const str = decodeUTF8(bytes.buffer.slice(offset, offset + len))
        offset += len
        return str
      }

      switch (type) {
        case PhoneAgentType.ASR_PARTIAL:
        case PhoneAgentType.ASR_FINAL:
        case PhoneAgentType.AGENT_COMPLETE:
          return { type, text: readU16Str() }
        case PhoneAgentType.ASR_SENTENCE: {
          const index = bytes[offset++]
          return { type, index, text: readU16Str() }
        }
        case PhoneAgentType.AGENT_DELTA:
          return { type, delta: readU16Str() }
        case PhoneAgentType.ASR_ERROR:
        case PhoneAgentType.AGENT_ERROR:
        case PhoneAgentType.ERROR:
          return { type, error: readU16Str() }
        default:
          console.log('[PhoneAgentProtocol] decode: unknown type 0x' + type.toString(16))
          return null
      }
    } catch (e) {
      console.error('[PhoneAgentProtocol] decode error', e)
      return null
    }
  }
}

// ── PubSubStreamConnection ──

class PubSubStreamConnection {
  constructor(connId, localDeviceId, serverDeviceId, publishFn) {
    this._connId = connId
    this._connIdBytes = connIdToBytes(connId)
    this._localDeviceId = localDeviceId
    this._serverDeviceId = serverDeviceId
    this._serverTopic = TOPIC_STREAM_PREFIX + serverDeviceId
    this._publishFn = publishFn
    this._state = ConnectionState.CONNECTED
    this._sendSeq = 1
    this._lastActivityTime = Date.now()
  }

  send(payload) {
    if (this._state !== ConnectionState.CONNECTED) {
      console.log('[LyraStream] send: not connected, state=' + this._state)
      return
    }
    const seq = this._sendSeq++
    this._publishFn(this._serverTopic, FrameTypeCode.CODE_DATA, {
      connId: this._connId, connIdBytes: this._connIdBytes, seq, payload,
    })
  }

  close(reason) {
    reason = reason || 'normal'
    if (this._state === ConnectionState.CLOSING || this._state === ConnectionState.CLOSED) return
    console.log('[LyraStream] connection.close, reason=' + reason)
    this._state = ConnectionState.CLOSING
    this._publishFn(this._serverTopic, FrameTypeCode.CODE_CLOSE, { connId: this._connId, reason })
  }

  getConnectionId() { return this._connId }
  getServerDeviceId() { return this._serverDeviceId }
  isConnected() { return this._state === ConnectionState.CONNECTED }
  getState() { return this._state }
  getLastActivityTime() { return this._lastActivityTime }

  _setState(s) { this._state = s }
  _touchActivity() { this._lastActivityTime = Date.now() }
}

// ── LyraStreamClient ──

class LyraStreamClient {
  constructor(options = {}) {
    this._config = Object.assign({}, DEFAULT_CONFIG, options.config)
    this._listener = null
    this._connection = null
    this._state = ConnectionState.IDLE
    this._localDeviceId = null
    this._serverDeviceId = null
    this._connId = null
    this._connectTimer = null
    this._heartbeatTimer = null
    this._closeAckTimer = null
    this._missedHeartbeats = 0
    this._discoveryTimer = null
    this._discoveryRetries = 0
    this._expectedSeq = 1
    this._seqBuffer = new Map()
  }

  setListener(listener) { this._listener = listener }

  connect(localDeviceId) {
    if (this._state !== ConnectionState.IDLE && this._state !== ConnectionState.CLOSED) {
      console.log('[LyraStream] connect: invalid state ' + this._state)
      return
    }
    console.log('[LyraStream] connect called, localDeviceId=' + localDeviceId)
    this._localDeviceId = localDeviceId
    this._serverDeviceId = null
    this._connId = shortUUID()
    this._state = ConnectionState.DISCOVERING
    this._expectedSeq = 1
    this._seqBuffer.clear()
    this._missedHeartbeats = 0
    this._discoveryRetries = 0
    this._subscribeDeviceFound()
    this._sendDeviceQuery()
  }

  send(payload) {
    if (this._connection) {
      this._connection.send(payload)
    } else {
      console.log('[LyraStream] send: no active connection')
    }
  }

  // 强制关闭，不等 close_ack，立即清理所有资源
  forceClose() {
    console.log('[LyraStream] forceClose called, state=' + this._state)
    const conn = this._connection
    if (conn) {
      // 尽力发一个 close 帧，但不等回复
      try { conn.close('force_close') } catch (e) {}
    }
    this._cleanup()
    this._state = ConnectionState.IDLE
  }

  close() {
    console.log('[LyraStream] close called, state=' + this._state)
    if (!this._connection) {
      this._cleanup()
      return
    }
    this._connection.close('normal')
    this._state = ConnectionState.CLOSING
    this._connection._setState(ConnectionState.CLOSING)
    this._stopHeartbeat()
    this._closeAckTimer = setTimeout(() => {
      this._closeAckTimer = null
      this._doDisconnect('close_ack_timeout')
    }, this._config.closeAckTimeoutMs)
  }

  getConnection() { return this._connection }
  isConnected() { return this._state === ConnectionState.CONNECTED }

  _sendDeviceQuery() {
    if (this._state !== ConnectionState.DISCOVERING) return
    this._discoveryRetries++
    console.log('[LyraStream] device_query attempt ' + this._discoveryRetries + '/' + this._config.discoveryMaxRetries)
    messagecenter.publish({
      topic: TOPIC_DEVICE_QUERY,
      data: {
        basedata: new Uint8Array([FrameTypeCode.CODE_DEVICE_QUERY]).buffer,
        extenddata: new Uint8Array(encodeUTF8(JSON.stringify({
          type: FrameType.DEVICE_QUERY,
          from: this._localDeviceId,
        }))).buffer,
        type: 0,
      },
      success: () => { console.log('[LyraStream] device_query published') },
      fail: (_errData, code) => { console.error('[LyraStream] device_query publish fail, code=' + code) },
    })
    if (this._discoveryRetries < this._config.discoveryMaxRetries) {
      this._discoveryTimer = setTimeout(() => {
        this._discoveryTimer = null
        this._sendDeviceQuery()
      }, this._config.discoveryRetryIntervalMs)
    } else {
      this._discoveryTimer = setTimeout(() => {
        this._discoveryTimer = null
        if (this._state === ConnectionState.DISCOVERING) {
          console.log('[LyraStream] discovery timeout after ' + this._discoveryRetries + ' retries')
          this._cleanup()
          this._state = ConnectionState.IDLE
          if (this._listener && this._listener.onConnectFailed) {
            this._listener.onConnectFailed('discovery_timeout')
          }
        }
      }, this._config.discoveryRetryIntervalMs)
    }
  }

  _stopDiscovery() {
    console.log('[LyraStream] stopping discovery, retries=' + this._discoveryRetries)
    if (this._discoveryTimer) {
      clearTimeout(this._discoveryTimer)
      this._discoveryTimer = null
    }
    this._unsubscribeDeviceFound()
  }

  _subscribeDeviceFound() {
    messagecenter.subscribe({
      topic: TOPIC_DEVICE_FOUND,
      listener: (_deviceid, _topicname, data) => { this._onDeviceFound(data) },
      success: () => { console.log('[LyraStream] subscribed to ' + TOPIC_DEVICE_FOUND) },
      fail: (_data, code) => { console.error('[LyraStream] subscribe device_found fail, code=' + code) },
    })
  }

  _unsubscribeDeviceFound() {
    console.log('[LyraStream] unsubscribing from ' + TOPIC_DEVICE_FOUND)
    messagecenter.unsubscribe({
      topic: TOPIC_DEVICE_FOUND,
      success: () => { console.log('[LyraStream] unsubscribed from ' + TOPIC_DEVICE_FOUND) },
      fail: (_data, code) => { console.log('[LyraStream] unsubscribe device_found fail, code=' + code) },
    })
  }

  _onDeviceFound(data) {
    console.log('[LyraStream] device_found callback received, state=' + this._state)
    if (this._state !== ConnectionState.DISCOVERING) return
    let serverDeviceId = null
    try {
      const baseBytes = new Uint8Array(data.basedata)
      console.log('[LyraStream] device_found raw: baseBytes=' + JSON.stringify([...baseBytes]) + ' data.extenddata=' + JSON.stringify(data.extenddata))
      if (baseBytes.length > 0 && baseBytes[0] !== FrameTypeCode.CODE_DEVICE_FOUND) {
        console.log('[LyraStream] unexpected discovery baseData: 0x' + baseBytes[0].toString(16))
        return
      }
      const str = decodeUTF8(data.extenddata)
      const obj = JSON.parse(str)
      if (obj.type !== FrameType.DEVICE_FOUND) {
        console.log('[LyraStream] device_found type mismatch: ' + obj.type)
        return
      }
      serverDeviceId = obj.deviceId
    } catch (e) {
      console.error('[LyraStream] parse device_found error', e)
      return
    }
    if (!serverDeviceId) return
    console.log('[LyraStream] device found, serverDeviceId=' + serverDeviceId)
    this._serverDeviceId = serverDeviceId
    setTimeout(() => {
      this._stopDiscovery()
      this._subscribeLocal()
      this._state = ConnectionState.CONNECTING
      const serverTopic = TOPIC_STREAM_PREFIX + this._serverDeviceId
      console.log('[LyraStream] sending stream_connect to ' + serverTopic + ', connId=' + this._connId)
      this._publish(serverTopic, FrameTypeCode.CODE_CONNECT, {
        connId: this._connId,
        seq: 0,
        deviceId: this._localDeviceId,
      })
      this._connectTimer = setTimeout(() => {
        this._connectTimer = null
        if (this._state === ConnectionState.CONNECTING) {
          console.log('[LyraStream] connect handshake timeout')
          this._cleanup()
          this._state = ConnectionState.IDLE
          if (this._listener && this._listener.onConnectFailed) {
            this._listener.onConnectFailed('connect_timeout')
          }
        }
      }, this._config.connectTimeoutMs)
    }, 0)
  }

  _subscribeLocal() {
    const localTopic = TOPIC_STREAM_PREFIX + this._localDeviceId
    messagecenter.subscribe({
      topic: localTopic,
      listener: (_deviceid, _topicname, data) => { this._onMessage(data) },
      success: () => { console.log('[LyraStream] subscribed to ' + localTopic) },
      fail: (_data, code) => { console.error('[LyraStream] subscribe local fail, code=' + code) },
    })
  }

  _unsubscribeLocal() {
    if (!this._localDeviceId) return
    const localTopic = TOPIC_STREAM_PREFIX + this._localDeviceId
    console.log('[LyraStream] unsubscribing from ' + localTopic)
    messagecenter.unsubscribe({
      topic: localTopic,
      success: () => { console.log('[LyraStream] unsubscribed from ' + localTopic) },
      fail: (_data, code) => { console.log('[LyraStream] unsubscribe local fail, code=' + code) },
    })
  }

  _onMessage(data) {
    const frame = decodeFrame(data)
    if (!frame) {
      console.log('[LyraStream] received unparseable frame on local topic')
      return
    }
    if (frame.connId && frame.connId !== this._connId) {
      return
    }
    switch (frame.typeCode) {
      case FrameTypeCode.CODE_CONNECT_ACK:    this._handleConnectAck(frame); break
      case FrameTypeCode.CODE_CONNECT_REJECT: this._handleConnectReject(frame); break
      case FrameTypeCode.CODE_DATA:           this._handleData(frame); break
      case FrameTypeCode.CODE_HEARTBEAT:      this._handleHeartbeat(frame); break
      case FrameTypeCode.CODE_HEARTBEAT_ACK:  this._handleHeartbeatAck(frame); break
      case FrameTypeCode.CODE_CLOSE:          this._handleClose(frame); break
      case FrameTypeCode.CODE_CLOSE_ACK:      this._handleCloseAck(frame); break
      default: console.log('[LyraStream] unknown frame typeCode: 0x' + frame.typeCode.toString(16))
    }
  }

  _handleConnectAck() {
    if (this._state !== ConnectionState.CONNECTING) return
    this._clearConnectTimer()
    this._state = ConnectionState.CONNECTED
    console.log('[LyraStream] connect_ack received, state → CONNECTED, connId=' + this._connId)
    this._connection = new PubSubStreamConnection(
      this._connId, this._localDeviceId, this._serverDeviceId,
      (topic, type, fields) => this._publish(topic, type, fields)
    )
    this._connection._touchActivity()
    this._startHeartbeat()
    if (this._listener && this._listener.onConnected) {
      this._listener.onConnected(this._connection)
    }
  }

  _handleConnectReject(frame) {
    if (this._state !== ConnectionState.CONNECTING) return
    console.log('[LyraStream] connect_reject received, reason=' + (frame.reason || 'rejected'))
    this._clearConnectTimer()
    this._cleanup()
    this._state = ConnectionState.IDLE
    if (this._listener && this._listener.onConnectFailed) {
      this._listener.onConnectFailed(frame.reason || 'rejected')
    }
  }

  _handleData(frame) {
    if (this._state !== ConnectionState.CONNECTED || !this._connection) return
    this._connection._touchActivity()
    this._resetHeartbeat()
    this._missedHeartbeats = 0
    const seq = frame.seq
    if (seq === this._expectedSeq) {
      this._deliverPayload(frame.payload)
      this._expectedSeq++
      this._flushSeqBuffer()
    } else if (seq > this._expectedSeq) {
      if (seq - this._expectedSeq > this._config.maxSeqGap) {
        console.error('[LyraStream] seq gap too large: got=' + seq + ' expected=' + this._expectedSeq + ', closing')
        this.close()
        return
      }
      this._seqBuffer.set(seq, frame.payload)
    } else {
      // stale, discard
    }
  }

  _flushSeqBuffer() {
    while (this._seqBuffer.has(this._expectedSeq)) {
      const payload = this._seqBuffer.get(this._expectedSeq)
      this._seqBuffer.delete(this._expectedSeq)
      this._deliverPayload(payload)
      this._expectedSeq++
    }
  }

  _deliverPayload(payload) {
    if (this._listener && this._listener.onDataReceived && this._connection) {
      this._listener.onDataReceived(this._connection, payload)
    }
  }

  _handleHeartbeat(frame) {
    if (this._state !== ConnectionState.CONNECTED || !this._connection) return
    this._connection._touchActivity()
    this._resetHeartbeat()
    this._missedHeartbeats = 0
    this._publish(
      TOPIC_STREAM_PREFIX + this._serverDeviceId,
      FrameTypeCode.CODE_HEARTBEAT_ACK,
      { connId: this._connId, ts: frame.ts }
    )
  }

  _handleHeartbeatAck() {
    if (this._state !== ConnectionState.CONNECTED || !this._connection) return
    this._connection._touchActivity()
    this._resetHeartbeat()
    this._missedHeartbeats = 0
  }

  _handleClose(frame) {
    if (!this._connection) return
    console.log('[LyraStream] close received from server, reason=' + (frame.reason || 'remote_close'))
    this._publish(
      TOPIC_STREAM_PREFIX + this._serverDeviceId,
      FrameTypeCode.CODE_CLOSE_ACK,
      { connId: this._connId }
    )
    this._doDisconnect(frame.reason || 'remote_close')
  }

  _handleCloseAck() {
    if (this._state !== ConnectionState.CLOSING) return
    console.log('[LyraStream] close_ack received')
    this._clearCloseAckTimer()
    this._doDisconnect('normal')
  }

  _startHeartbeat() {
    this._stopHeartbeat()
    this._heartbeatTimer = setTimeout(() => { this._sendHeartbeat() }, this._config.heartbeatIntervalMs)
  }

  _resetHeartbeat() { this._startHeartbeat() }

  _stopHeartbeat() {
    if (this._heartbeatTimer) {
      clearTimeout(this._heartbeatTimer)
      this._heartbeatTimer = null
    }
  }

  _sendHeartbeat() {
    if (this._state !== ConnectionState.CONNECTED || !this._connection) return
    this._missedHeartbeats++
    if (this._missedHeartbeats >= this._config.maxMissedHeartbeats) {
      console.log('[LyraStream] heartbeat timeout, missed=' + this._missedHeartbeats + ', disconnecting')
      this._doDisconnect('heartbeat_timeout')
      return
    }
    this._publish(
      TOPIC_STREAM_PREFIX + this._serverDeviceId,
      FrameTypeCode.CODE_HEARTBEAT,
      { connId: this._connId, ts: Date.now() }
    )
    let nextInterval = this._config.heartbeatIntervalMs
    if (this._missedHeartbeats === 1) nextInterval = 5000
    else if (this._missedHeartbeats >= 2) nextInterval = 3000
    this._heartbeatTimer = setTimeout(() => { this._sendHeartbeat() }, nextInterval)
  }

  _publish(topic, typeCode, fields) {
    const data = encodeFrame(typeCode, fields)
    messagecenter.publish({
      topic,
      data,
      fail: (_errData, code) => {
        console.log('[LyraStream] publish fail, topic=' + topic + ' typeCode=0x' + typeCode.toString(16) + ' code=' + code)
      },
    })
  }

  _doDisconnect(reason) {
    console.log('[LyraStream] disconnecting, reason=' + reason)
    const conn = this._connection
    this._cleanup()
    this._state = ConnectionState.IDLE
    if (conn && this._listener && this._listener.onDisconnected) {
      this._listener.onDisconnected(conn, reason)
    }
  }

  _cleanup() {
    console.log('[LyraStream] cleanup, state=' + this._state)
    this._clearConnectTimer()
    this._stopDiscovery()
    this._stopHeartbeat()
    this._clearCloseAckTimer()
    this._unsubscribeLocal()
    this._seqBuffer.clear()
    if (this._connection) {
      this._connection._setState(ConnectionState.CLOSED)
      this._connection = null
    }
  }

  _clearConnectTimer() {
    if (this._connectTimer) {
      clearTimeout(this._connectTimer)
      this._connectTimer = null
    }
  }

  _clearCloseAckTimer() {
    if (this._closeAckTimer) {
      clearTimeout(this._closeAckTimer)
      this._closeAckTimer = null
    }
  }
}

export default LyraStreamClient
export { LyraStreamClient, PubSubStreamConnection, ConnectionState, FrameType, FrameTypeCode, PhoneAgentType, PhoneAgentProtocol, DEFAULT_CONFIG }

