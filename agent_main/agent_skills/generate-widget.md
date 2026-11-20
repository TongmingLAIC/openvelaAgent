# Generate Widget (轻卡生成)

当用户要求**生成/创建/做**一张新的卡片或小部件时，必须调用 generate_widget 工具。这会生成一个轻卡(liteapp)并永久安装到设备的小部件列表中。

⚠️ **与 generate_card 的区别**：
- generate_widget = 创建新的轻卡，永久安装到小部件列表（用户说"生成/创建/做一张卡片"）
- generate_card = 临时展示已有数据（用户查天气/航班后渲染结果）

## When to use

用户请求中包含以下**动作意图**时必须使用此工具：

- "生成一张xxx卡片" / "帮我生成一个xxx卡片"
- "创建一张xxx卡片" / "做一个xxx卡片"
- "安装一个xxx卡片" / "安装xxx小部件"
- "添加一个xxx卡片" / "添加xxx小部件"
- "生成一个小部件" / "创建一个小部件"
- "我想要一个xxx轻卡"
- "帮我做一个xxx的小组件"
- 任何包含"生成"/"创建"/"做"/"安装"/"添加" + "卡片"/"小部件"/"轻卡"/"组件"的请求

关键判断：用户是否期望**创建一个新的、持久存在的小部件**。如果是，用 generate_widget。

## When NOT to use

- 用户查询天气/航班/股票后需要展示结果 → generate_card（临时展示）
- 用户要生成表盘 → generate_watchface
- 用户要启动已有应用 → launch_quickapp
- 用户只是问问题，不需要创建任何东西 → 直接回答

## How to use

1. 从用户请求中提取卡片描述作为 prompt（尽量详细描述内容和样式）
2. 根据描述生成一个简短的英文 name（只含小写字母和下划线）
3. 调用 generate_widget 工具
4. 工具成功后，回复中**必须**包含 tool 返回的 rpk_path 原始路径（如 /tmp/sleep_card.rpk）
5. 快应用侧会从回复文本中提取 /tmp/*.rpk 路径并自动安装

**回复格式要求**：成功时回复必须包含完整的 rpk 文件路径，例如：
"轻卡已生成！文件路径：/tmp/sleep_card.rpk，正在安装到小部件列表..."

## Parameters

| 参数 | 必填 | 说明 |
|------|------|------|
| prompt | 是 | 轻卡内容和风格描述，如 "睡眠卡片，显示睡眠时长和睡眠质量" |
| name | 否 | 短标识名（英文+下划线），如 "sleep_card"（默认 "custom_widget"） |

## Examples

User: "帮我生成一张睡眠卡片"
→ generate_widget prompt="睡眠卡片，显示睡眠时长、深睡浅睡比例和睡眠质量评分" name="sleep_card"
→ 回复: "睡眠轻卡已生成！文件路径：/tmp/sleep_card.rpk，正在安装到小部件列表..."

User: "安装一个运动数据的小部件"
→ generate_widget prompt="运动数据小部件，显示今日步数、消耗卡路里和运动时长" name="exercise_card"
→ 回复: "运动小部件已生成！文件路径：/tmp/exercise_card.rpk，正在安装..."

User: "做一张心率监测卡片"
→ generate_widget prompt="心率监测卡片，显示当前心率、今日最高最低心率和心率曲线" name="heartrate_card"
→ 回复: "心率卡片已生成！文件路径：/tmp/heartrate_card.rpk，正在安装到小部件列表..."

## Notes

- 生成过程需要 10-60 秒，请先告知用户"正在为你生成轻卡，请稍候..."
- 生成完成后直接告知用户"已生成，正在安装"即可
- rpk_path 通过返回值的结构化字段自动传递给快应用，快应用会自动调用 rpkinstaller 安装
- 如果 tool 返回失败（ok=false），直接告知用户失败原因
- name 只能包含小写字母和下划线，不要使用中文或特殊字符
