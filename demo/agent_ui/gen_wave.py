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

"""
生成 ASR 音波动画序列帧 (25帧, 128x60, RGBA PNG)
竖条形音波, 中间高两边低, 25fps (duration=40ms)
所有运动都基于正弦函数, 保证首尾完全无缝循环
"""
import math
import random
from PIL import Image, ImageDraw

W, H = 128, 60
FRAMES = 25
BAR_W = 2
GAP = 2
STEP = BAR_W + GAP
NUM_BARS = W // STEP
COLOR = (255, 255, 255)
MIN_H = 4
MAX_H = H - 8
RADIUS = 1

# 高斯钟形基础高度
base_heights = []
for i in range(NUM_BARS):
    t = (i - NUM_BARS / 2) / (NUM_BARS / 2)
    base_heights.append(0.35 + 0.65 * math.exp(-3 * t * t))

# 每根 bar 两层正弦叠加, 频率全部为整数, 保证周期性
random.seed(42)
bar_params = []
for i in range(NUM_BARS):
    bar_params.append({
        'freq1': random.choice([1, 2, 3]),
        'phase1': random.uniform(0, math.pi * 2),
        'freq2': random.choice([2, 3, 5]),       # 第二层微扰, 也是整数频率
        'phase2': random.uniform(0, math.pi * 2),
        'amp2': random.uniform(0.05, 0.12),       # 微扰幅度
    })

for frame in range(FRAMES):
    img = Image.new('RGBA', (W, H), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)
    t = frame / FRAMES * math.pi * 2

    for i in range(NUM_BARS):
        p = bar_params[i]
        # 主波 + 微扰波, 全部是整数频率正弦, 天然循环
        wave = math.sin(t * p['freq1'] + p['phase1'])
        jitter = p['amp2'] * math.sin(t * p['freq2'] + p['phase2'])
        ratio = base_heights[i] * (0.45 + 0.55 * wave) + jitter
        ratio = max(0.08, min(1.0, ratio))
        bar_h = int(MIN_H + (MAX_H - MIN_H) * ratio)

        x = i * STEP + (W - NUM_BARS * STEP) // 2
        y_top = (H - bar_h) // 2
        y_bot = y_top + bar_h

        draw.rounded_rectangle(
            [x, y_top, x + BAR_W, y_bot],
            radius=RADIUS,
            fill=(*COLOR, 230)
        )

    img.save(f'src/common/images/wave/wave_{frame}.png')

# 验证首尾连续性
print('Verifying loop continuity...')
for i in range(NUM_BARS):
    p = bar_params[i]
    t0 = 0
    t25 = math.pi * 2  # frame 25 == frame 0
    v0 = math.sin(t0 * p['freq1'] + p['phase1'])
    v1 = math.sin(t25 * p['freq1'] + p['phase1'])
    diff = abs(v0 - v1)
    if diff > 1e-10:
        print(f'  WARNING bar {i}: diff={diff}')
        break
else:
    print('  All bars perfectly continuous.')

print(f'Done, {FRAMES} frames @ 25fps (duration=40ms)')
