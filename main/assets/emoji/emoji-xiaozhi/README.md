# 小墨表情包 · 28 张

小智（Xiaozhi）AI 提醒工具用的 28 张表情，跑在 movecall-moji 板子上
（ESP32-S3，1.28 英寸 240×240 圆形 GC9A01 屏）。名字 = 小智服务端的
`EMOJI_MAP` 21 个标准情绪名 + 7 张状态脸。

## 28 张一览（全家福 7×4 排布顺序）

| 行 | 表情（英文 · 中文） |
|---|---|
| 1 | neutral · 中性、sleepy · 困、cool · 酷、happy · 开心、hi · 问候、funny · 搞笑、laughing · 大笑 |
| 2 | listening · 聆听、thinking · 思考、speaking · 说话、connecting · 连接中、disconnected · 取消/断开、bored · 无聊、relaxed · 放松 |
| 3 | sad · 难过、crying · 大哭、angry · 生气、shocked · 震惊、surprised · 惊讶、embarrassed · 尴尬、confused · 困惑 |
| 4 | loving · 喜欢、winking · 眨眼、excited · 兴奋、kissy · 飞吻、delicious · 好吃、confident · 自信、silly · 傻 |

其中 21 张是小智 `EMOJI_MAP` 的标准名（funny、crying、angry、sad、
loving、surprised、shocked、thinking、relaxed、sleepy、silly、confused、
neutral、happy、laughing、embarrassed、winking、cool、delicious、kissy、
confident），其余 7 张是状态脸（listening、speaking、connecting、
disconnected、hi、bored、excited）。名字缺失时板子会回退到文字，
所以 28 个名字一个都不能少。

## 怎么做出来的

- 5 张原版：neutral、sleepy、cool、happy、hi，直接从小智官方固件
  `For_MOJI_20250318.bin` 里抠出来的 GIF（240×240，白墨黑底），原样保留。
- 23 张生成：`gen.py`，PIL 4 倍超采样画图再 LANCZOS 下采样到 240×240，
  每张 20 帧 × 100ms = 2.0 秒循环。底眼统一用原版实测几何：
  22×50 胶囊，中心 (80,118)/(160,118)，墨色 (240,242,255)。
- 帧数例外（原版 5 张不是 20 帧）：neutral 22 帧、happy 29 帧、
  cool 22 帧、hi 19 帧、sleepy 20 帧；其余 23 张都是 20 帧。
- 全家福：`make_family_28.py`，7 列 × 4 行，出动图
  `all-28-animated-v1.gif` 和静态 `family-28-v1.png`。

## 怎么重生成

```bash
# 只重生成第一批 5 张（listening / thinking / speaking / connecting / cancel）
python3 gen.py

# 其余脸逐张生成，例如：
python3 -c "import gen; gen.save_gif(gen.funny(), 'xiaodou-funny.gif')"
```

注意：`confident()` 要从原版 cool GIF 里抠墨镜像素，依赖
`~/workspace/xiaodou-emoji/xiaodou-2.gif` 这个绝对路径，换机器
重生成时先把这张 GIF 放到对应位置（或改路径）。

重建全家福：

```bash
python3 make_family_28.py   # 读 collection-28/，写 expand/ 下的两张全家福
```

## 重要：28 张 GIF 不在这次推送里

GitHub 连接器只能推 UTF-8 文本，推不了二进制 GIF，所以这次推送
只有 `gen.py`、`make_family_28.py` 和本文档。28 张 GIF 要从
自己的电脑上推（见压缩包里的 `PUSH-README.txt`），目标路径
同样是 `assets/emoji-xiaozhi/`：

```
neutral.gif  sleepy.gif   cool.gif     happy.gif    hi.gif
funny.gif    laughing.gif listening.gif thinking.gif speaking.gif
connecting.gif disconnected.gif bored.gif  relaxed.gif
sad.gif      crying.gif   angry.gif    shocked.gif  surprised.gif
embarrassed.gif confused.gif loving.gif  winking.gif
excited.gif  kissy.gif    delicious.gif confident.gif silly.gif
```

全家福两张（`all-28-animated-v1.gif`、`family-28-v1.png`）也一并放在
`assets/emoji-xiaozhi/` 下。

## 审稿记录

2026-12-03 当晚逐张验收，8 张新脸的定版决定见
`notes/设计-小墨表情-28张.md`。其中 funny v6 已定稿，
relaxed 只是暂通过。
