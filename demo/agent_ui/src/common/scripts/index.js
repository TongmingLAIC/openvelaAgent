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

const _B64_CHARS = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/'

function btoa(str) {
  let result = '', i = 0
  const bytes = Array.from(str).map(c => c.charCodeAt(0))
  while (i < bytes.length) {
    const b0 = bytes[i++], b1 = bytes[i++], b2 = bytes[i++]
    result += _B64_CHARS[b0 >> 2]
    result += _B64_CHARS[((b0 & 3) << 4) | (b1 >> 4)]
    result += b1 !== undefined ? _B64_CHARS[((b1 & 15) << 2) | (b2 >> 6)] : '='
    result += b2 !== undefined ? _B64_CHARS[b2 & 63] : '='
  }
  return result
}

function atob(str) {
  const lookup = {}
  for (let i = 0; i < _B64_CHARS.length; i++) lookup[_B64_CHARS[i]] = i
  str = str.replace(/\s/g, '')
  const padLen = (str.match(/=+$/) || [''])[0].length
  str = str.replace(/=+$/, '')
  const bytes = []
  let i = 0
  while (i < str.length) {
    const e0 = lookup[str[i++]]
    const e1 = lookup[str[i++]]
    const e2 = i < str.length ? lookup[str[i++]] : 0
    const e3 = i < str.length ? lookup[str[i++]] : 0
    bytes.push((e0 << 2) | (e1 >> 4))
    bytes.push(((e1 & 15) << 4) | (e2 >> 2))
    bytes.push(((e2 & 3) << 6) | e3)
  }
  const trimmed = padLen > 0 ? bytes.slice(0, -padLen) : bytes
  return trimmed.map(b => String.fromCharCode(b)).join('')
}

export function uuid_v4() {
  return 'xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx'.replace(/[xy]/g, function(c) {
    var r = Math.random() * 16 | 0,
      v = c == 'x' ? r : (r & 0x3 | 0x8)
    return v.toString(16)
  })
}

/**
 * 将Vela的异步 API 转换成 Promise
 * @param {Object} feature
 * @param {String} methodName
 * @returns
 */
export function promisify(feature, methodName) {
  if (typeof feature !== 'object') {
    throw Error('[promisify] the type of `feature` should be object')
  }
  if (typeof methodName !== 'string') {
    throw Error('[promisify] the type of `methodName` should be string')
  }
  if (typeof feature[methodName] !== 'function') {
    throw Error('[promisify] the type of `fn` should be function')
  }
  let fn = feature[methodName]
  return (opts = {}) => {
    let { success, fail, complete, ...args } = opts
    if (
      typeof success === 'function' ||
      typeof fail === 'function' ||
      typeof complete === 'function'
    ) {
      console.warn('[promisify] [WARN] The `success`, `fail` and `complete` callback will be ignored')
    }
    return new Promise((resolve, reject) => {
      try {
        fn.call(feature, {
          ...args,
          success: (data) => { resolve(data) },
          fail: (data, code) => {
            let err = new Error(data)
            err.code = code
            reject(err)
          }
        })
      } catch (error) {
        reject(error)
      }
    })
  }
}

const XOR_KEY = 'phone_agent_xor_key_vela'

// 字符串转 UTF-8 字节数组
function strToBytes(str) {
  const bytes = []
  for (let i = 0; i < str.length; i++) {
    const code = str.charCodeAt(i)
    if (code < 0x80) {
      bytes.push(code)
    } else if (code < 0x800) {
      bytes.push(0xC0 | (code >> 6), 0x80 | (code & 0x3F))
    } else {
      bytes.push(0xE0 | (code >> 12), 0x80 | ((code >> 6) & 0x3F), 0x80 | (code & 0x3F))
    }
  }
  return bytes
}

// UTF-8 字节数组转字符串
function bytesToStr(bytes) {
  let str = '', i = 0
  while (i < bytes.length) {
    const b = bytes[i++]
    if (b < 0x80) {
      str += String.fromCharCode(b)
    } else if ((b & 0xE0) === 0xC0) {
      str += String.fromCharCode(((b & 0x1F) << 6) | (bytes[i++] & 0x3F))
    } else {
      str += String.fromCharCode(((b & 0x0F) << 12) | ((bytes[i++] & 0x3F) << 6) | (bytes[i++] & 0x3F))
    }
  }
  return str
}

/**
 * 编码：UTF-8 字节 XOR 混淆 + Base64
 * @param {string} str 原始字符串
 * @param {string} salt 拼接到 XOR_KEY 后的字符串
 * @returns {string} 编码后的 Base64 字符串
 */
export function xorEncode(str, salt = '') {
  const key = XOR_KEY + salt
  const keyBytes = strToBytes(key)
  const keyLen = keyBytes.length
  const bytes = strToBytes(str)
  const xored = bytes.map((b, i) => b ^ keyBytes[i % keyLen])
  // 避免大数组 spread 展开导致栈溢出
  let raw = ''
  for (let i = 0; i < xored.length; i++) raw += String.fromCharCode(xored[i])
  return btoa(raw)
}

/**
 * 解码：Base64 解码 + XOR 还原
 * @param {string} encoded 编码后的 Base64 字符串
 * @param {string} salt 拼接到 XOR_KEY 后的字符串
 * @returns {string} 原始字符串
 */
export function xorDecode(encoded, salt = '') {
  const key = XOR_KEY + salt
  const keyBytes = strToBytes(key)
  const keyLen = keyBytes.length
  const raw = atob(encoded)
  const bytes = Array.from(raw).map((c, i) => c.charCodeAt(0) ^ keyBytes[i % keyLen])
  return bytesToStr(bytes)
}
