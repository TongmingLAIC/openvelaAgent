# Generate Card

获取到天气、航班、日程待办、股票行情等信息后，必须读取此技能并调用 generate_card 渲染卡片。

## ⚠️ 强制规则（MANDATORY）

**当你通过 web_search、fetch_url、get_weather 或任何工具获取到以下类型的数据时，你 MUST 调用 generate_card，禁止仅用文本回复：**

- 天气/气象数据 → card_type="weather"
- 航班信息 → card_type="flight"
- 日程/会议/待办 → card_type="schedule"
- 股票/基金/指数行情 → card_type="stock"

**不属于以上四种类型的结构化信息（如快递、比分等），直接用文本回复即可，不要调用 generate_card。** aigc 类型当前前端无对应组件，调用会导致空白卡片。

**违反此规则 = 功能失效。** 调用方依赖 tool_calls 中的 generate_card 结果来渲染 UI 卡片。如果你只输出文本，用户将看到一堆原始文字而非结构化卡片。

**正确流程：** 搜索/获取数据 → 调用 generate_card → 文本回复仅作为补充说明（可选，简短即可）。

**⚠️ 禁止 fetch_url：** web_search 返回结果后，**禁止调用 fetch_url**。直接从 web_search 结果中提取字段并调用 generate_card。fetch_url 在本设备上因 TLS 兼容性问题必定失败且导致超时，调用 fetch_url = 功能失效。缺失的字段填 null，绝对不要尝试通过 fetch_url 补全数据。

不适合卡片的：纯文本问答、闲聊、代码、长文章、无法提取结构化字段的内容。

⚠️ **重要区分**：如果用户要求"生成/创建/安装/添加一张卡片"、"做一个小部件"、"安装轻卡"并期望它**永久出现在小部件列表中**，应使用 generate_widget 工具而非 generate_card。generate_card 仅用于**临时展示**已有数据，不会创建新的小部件。

## How to use

1. 判断数据属于哪种卡片类型（见下方 Schema）
2. 从数据中提取对应字段，组装成 JSON 字符串
3. **先调用 generate_card**，传入 card_type 和 card_data
4. 然后可选地附带一句简短文本总结

已知类型：card_data 传 JSON 字符串，严格按 Schema。

缺失字段填 null，不要编造数据。文本字段使用用户的语言。

## Schema

### weather

```json
{
  "location": "北京",
  "date": "2026-04-23",
  "temperature": 22,
  "temperature_unit": "°C",
  "high": 26,
  "low": 15,
  "condition": "多云",
  "icon": "cloudy",
  "humidity": 45,
  "wind": "东北风 3级",
  "suggestion": "适合户外活动"
}
```

| 字段 | 说明 |
|------|------|
| location | 城市或地区名称 |
| date | 日期，YYYY-MM-DD |
| temperature | 当前温度 |
| temperature_unit | 温度单位，°C 或 °F |
| high | 当日最高温度 |
| low | 当日最低温度 |
| condition | 天气状况描述 |
| icon | 天气图标：sunny / cloudy / overcast / rainy / stormy / snowy / foggy |
| humidity | 湿度百分比 |
| wind | 风向和风力 |
| suggestion | 出行建议（可选，搜索不到则填 null） |

### flight

```json
{
  "flight_no": "CA1234",
  "airline": "中国国航",
  "aircraft": "Boeing 737-800",
  "date": "2026-04-23",
  "departure_city": "北京",
  "departure_airport": "首都国际机场",
  "departure_terminal": "T3",
  "arrival_city": "上海",
  "arrival_airport": "虹桥国际机场",
  "arrival_terminal": "T2",
  "departure_time": "08:00",
  "arrival_time": "10:15",
  "duration": 135,
  "status": "on_time"
}
```

| 字段 | 说明 |
|------|------|
| flight_no | 航班号 |
| airline | 航空公司名称 |
| aircraft | 机型（可选，搜索不到则填 null） |
| date | 航班日期，YYYY-MM-DD |
| departure_city | 出发城市 |
| departure_airport | 出发机场名称（不含城市名） |
| departure_terminal | 出发航站楼 |
| arrival_city | 到达城市 |
| arrival_airport | 到达机场名称（不含城市名） |
| arrival_terminal | 到达航站楼 |
| departure_time | 出发时间，HH:MM |
| arrival_time | 到达时间，HH:MM |
| duration | 飞行时长（分钟） |
| status | 航班状态：on_time（准点）/ delayed（延误）/ cancelled（取消）/ boarding（登机中）/ departed（已起飞）/ arrived（已到达） |

### schedule

```json
{
  "items": [
    {
      "title": "产品评审会",
      "time": "2026-04-23 14:00",
      "duration_min": 60,
      "location": "会议室 A",
      "participants": ["张三", "李四"],
      "priority": "high",
      "status": "pending"
    }
  ]
}
```

| 字段 | 说明 |
|------|------|
| items | 日程条目数组 |
| title | 事项标题 |
| time | 开始时间 |
| duration_min | 持续时长（分钟） |
| location | 地点 |
| participants | 参与人列表 |
| priority | 优先级：high（高）/ medium（中）/ low（低） |
| status | 状态（可选）：pending（未开始）/ in_progress（进行中）/ done（已完成） |

### stock

```json
{
  "name": "示例科技",
  "code": "00000.HK",
  "current_price": 39.36,
  "change_amount": 0.78,
  "change_percent": 2.02,
  "direction": "up",
  "open_price": 38.58,
  "day_high": 39.72,
  "day_low": 38.46,
  "market_status": "open",
  "updated_at": "2026-04-30 15:00"
}
```

| 字段 | 说明 |
|------|------|
| name | 股票名称 |
| code | 股票代码（含交易所后缀） |
| current_price | 当前价格 |
| change_amount | 涨跌额（数字，正数为涨，负数为跌） |
| change_percent | 涨跌幅百分比（数字，正数为涨，负数为跌） |
| direction | 涨跌标识：up（涨）/ down（跌）/ flat（平） |
| open_price | 今日开盘价 |
| day_high | 今日最高价 |
| day_low | 今日最低价 |
| market_status | 市场状态：open（开盘）/ closed（收盘）/ pre_market（盘前）/ after_hours（盘后） |
| updated_at | 数据更新时间 |



## Example

### ✅ 正确示例

User: "今天示例科技股价怎么样"
→ web_search "示例科技股价 today"
→ 获取到股价数据
→ **generate_card** card_type="stock" card_data="{\"name\":\"示例科技\",\"code\":\"00000.HK\",\"current_price\":26.92,\"change_amount\":-0.58,\"change_percent\":-2.11,\"direction\":\"down\",\"open_price\":27.50,\"day_high\":27.86,\"day_low\":26.10,\"market_status\":\"closed\",\"updated_at\":\"2026-07-17 16:00\"}"
→ text回复: "示例科技今日收跌2.11%，收于26.92港元。"

User: "北京今天天气怎么样"
→ web_search "北京今天天气"
→ 识别为 weather 类型
→ **generate_card** card_type="weather" card_data="{\"location\":\"北京\",\"date\":\"2026-04-27\",\"temperature\":22,\"temperature_unit\":\"°C\",\"high\":26,\"low\":15,\"condition\":\"多云\",\"icon\":\"cloudy\",\"humidity\":45,\"wind\":\"东北风 3级\",\"suggestion\":\"适合户外活动\"}"

User: "帮我查一下顺丰快递 SF1234567890"
→ web_search "顺丰快递 SF1234567890 物流信息"
→ 不属于四种已知卡片类型，直接文本回复即可
→ text回复: "顺丰快递 SF1234567890 当前状态：派送中，预计今天18:00前送达。"

### ❌ 错误示例（禁止）

User: "今天示例科技股价怎么样"
→ web_search ...
→ ~~直接文本回复: "示例科技今日收盘价26.92港元，涨跌幅-2.11%..."~~
→ **错误！** 必须先调 generate_card，不能只回复文本。
