# 视频素材代理（Video Proxy）评估与真机瓶颈归属

> 状态：**P0 / P1 已真机验证；P2（A′ 自动导出硬闸）核心闭环已真机验证，
> 全量工程与菜单路径仍待实测**。对应发布版 v0.3.7。
> P1 原型是离线脚本工具链（`ProxyLayer/host-test/video-ab/make_video_proxy.py`），
> 尚未集成进插件，未改任何插件代码、DLL、语言包或 Release。
> 触发问题：「现在只支持图片素材，能否扩大到视频？」
> 关联：[`PRERENDER.md`](PRERENDER.md)（共用「内容指纹 + 跨帧缓存 + 导出硬闸」骨架）、
> [`TECHNICAL.md`](TECHNICAL.md) §5（现有代理实现与已知限制）、
> 工作区报告 `AviUtl2_ProxyLayer_v02_开箱即用修复与大图层性能实测.html` §10.28。

---

## 0. 一句话结论

**不能靠「放宽白名单」支持视频，但 HitFilm 式「代理视频文件」经真机 A/B 验证值得做。**

在反馈者提供的 `aps.aup2`（309 个视频对象）上，真机 2.1.18b 连续播放整帧
**median 494.4 ms ≈ 2 fps**；禁用全部 `動画ファイル` 后降到 **42.0 ms** ——
**视频对象及其下游占 91.5%**（逐帧口径 79–84%）。
这与「寄明月 PV」正好互补：那个工程瓶颈在次合成展开（`シーン` 36 个），
这个工程 `シーン` 引用为 **0**，瓶颈就在视频素材本身。

---

## 1. 需求是真实的

`C:\Users\Erazer1\Downloads\aps.aup2`（用户反馈 OFF 还原 bug 时提供的工程）：

| 指标 | 值 |
| --- | --- |
| 场景 | 2 个（Root / Thumbnail Rec，均 1920×1080@60） |
| 对象 / 效果实例 | 1339 / 3656 |
| `動画ファイル` 对象 | **309** |
| `音声付き=1` | 308 |
| `再生速度=0.00`（冻结帧） | 134 |
| `シーン` 引用 | **0**（没有次合成展开） |
| 峰值同时活跃对象 | 79（frame ~600） |
| `再生位置` 片段长度 | 312 组，**median 0.17 s**（起始 0–33 s） |
| `拡大率=50%` | 257 个 |
| 唯一素材路径 | 32 个视频 / 20 个图片，本机 0 个可访问 |

文件为 **LF 换行、无 BOM**、`version=2011802`；PV工程.aup2 才是 CRLF。

---

## 2. 真实素材规格（用户向反馈者取到一条）

`IMG_2329.MOV`，206.9 MB，正好是 29 个唯一 `IMG_####.MOV` 之一（被引用 1 次）。
本机无 ffprobe/ffmpeg，直接解析 ISO BMFF atom 树：

| 项 | 值 |
| --- | --- |
| 容器 / 编码 | `qt  ` / **3840×2160 HEVC Main 8-bit Level 5.1** |
| 色彩 | `colr=nclx` primaries=1 / transfer=1 / matrix=1 → BT.709 **SDR** |
| 帧率 | **59.96 fps VFR**（stts 27 组，delta 10 / 11 → 60 与 54.545 fps 混合） |
| 时长 / 帧数 / 码率 | 35.705 s / 2141 帧 / **48.6 Mbps** |
| GOP | 39 个 I 帧 ≈ **0.92 s**，随机 seek 平均要解 ~27 帧 |
| 轨道 | 6 条：`hvc1` + `mp4a` AAC 48 kHz 立体声 + 4 条 `mebx` 元数据 |
| 方向 | `tkhd` a=d=−1 + 平移(3840,2160) = **180°**（iPhone 录制方向元数据） |

> 用户看到的「上下颠倒」来自这个矩阵，与 ProxyLayer 无关。
> 原工程有 89 个 `ローテーション(90度回転=2)` + 35 个 `回転` 负责校正。

单帧未压缩 RGBA = 31.6 MB。真机最小验证（仅 `動画ファイル` + `標準描画`，
注入 L-SMASH）稳态 **21.2 ms / median 22.8 ms ≈ 45 fps** —— 单路 4K HEVC 解码不是大头，
**79 路并发 × 0.17 s 短片段 × 0.92 s GOP 随机 seek** 才是。

---

## 3. 为什么不能照搬现有架构

> 转码后端（解除 QSVEnc 绑定，改用 ffmpeg / NVEncC / 自定义命令模板）见
> [`ENCODER_BACKENDS.md`](ENCODER_BACKENDS.md)。导出端本身与编码器无关。

| 约束 | 证据 |
| --- | --- |
| **成本模型相反** | 现有收益来自「一次解码原图 → 生成代理 → 之后每帧 `SourceView empty{}` 不再请求原图」。缓存键 `MakeKey(file, div, w, h)` **不含帧号**，每文件一张；视频每帧内容不同 → 无法跨帧复用，每帧仍要解码全分辨率，还多一次降采样 + `set_image_data` → 净收益为负 |
| **音频会丢** | `filter_plugin_table` 只有 `FLAG_VIDEO \| FLAG_INPUT`，`func_proc_audio = nullptr`；`動画ファイル` 带 `音声付き=1` |
| **帧号语义** | 当前用无帧号 `get_image_file_cache(file)`。SDK 有 `get_video_file_cache(file, track, frame)` / `_by_time(...)` / `get_video_file_info(VIDEO_INFO)`，但要重写整条渲染路径：时间映射、track、VFR、逐帧 LRU 与内存配额 |
| **像素格式** | `INPUT_PIXEL_FORMAT::YUY2 / YC48` 已被现有代码拒绝，视频常用 YUV 输入 |
| **导出 / 还原** | 导出闸门现在只回 L0 原图；视频要回「原始 `動画ファイル` 逐帧」。OFF 还原要保存 8 个参数（`再生位置 / 再生速度 / トラック / ループ再生 / 音声付き / YUV / fps調整 / ファイル`），现在只存 2 个元数据 |
| **宿主前提** | `aviutl2.txt:391`「VRAM 数据缓存只有静止画是缓存对象」—— ProxyLayer 针对「静止画被反复解码」，对视频本来不成立 |

---

## 4. 真机四组 A/B（2026-11-20，AviUtl2 2.1.18b）

### 4.1 方法

- **路径重定向 + NTFS 硬链接**：32 个唯一视频路径 → 32 个硬链接（物理仅一份 206 MB，
  路径不同 ⇒ 宿主缓存键不同），图片替身指本地 `proxy-grid-2048.png`。
  只改 324 行 `ファイル=`，其余 46,663 行逐字节不变；派生到隔离目录，**原工程全程只读**。
- 4 组：`A-redirect` 基线 / `B-no-video`（309 个 `effect.disable=1`）/
  `C-no-audio`（308 个 `音声付き=0`）/ `D-no-scripts`（301 处重脚本 `effect.disable=1`）。
- 每组独立宿主进程 → 独占一个带时间戳的日志文件，天然切片。
  采集**连续播放**（SPACE 16 s）与**逐帧**（RIGHT × 25，不依赖播放快捷键）两个窗口。
- 真机启动会弹 **「failed load some objects」模态对话框**（缺 `ParallelCam` / `SVG` /
  `quantizer.aux2対象外` / `AutoClipping_S` 等第三方效果），它会吞掉 SPACE 并阻断 WM_CLOSE；
  脚本先消除对话框再测量。误差对 4 组一致，差值仍可比。
- `FileLogLevel` 本来就是 1（VERBOSE），**本次未改 ini**。

### 4.2 结果（同一帧区间 519→547）

| 变体 | PLAY mean | PLAY median | STEP mean | STEP median | n(STEP) |
| --- | --- | --- | --- | --- | --- |
| **A-redirect** | **494.4 ms** | 504.5 | **284.5 ms** | 181.0 | 40 |
| B-no-video | 42.0 | 36.2 | 41.0 | 37.3 | 189 |
| C-no-audio | 412.3 | 391.3 | 252.3 | 177.6 | 44 |
| D-no-scripts | 316.9 | 231.7 | 203.7 | 101.6 | 49 |

| 归因 | PLAY 口径 | STEP 口径（trimmed mean / median） | 判断 |
| --- | --- | --- | --- |
| **视频对象及其下游 A−B** | **452.4 ms = 91.5%** | **201.6 ms = 84.1% / 79.4%** | **主瓶颈，四种口径一致** |
| 重脚本效果链 A−D | 177.5 ms = 35.9% | 91.4 ms = 38.2% / 43.9% | 视频对象下游的子集，不可与 A−B 相加 |
| 音轨混流 A−C | 82.1 ms = 16.6% | 43.5 ms = 18.2% / 1.9% | 不稳定，主要落在长尾 |

A 基线 ≈ **2.02 fps**（PLAY）/ **3.51 fps**（STEP），场景要求 60 fps。

### 4.3 隔离夹具的两次失败（数据作废，留作踩坑记录）

1. 夹具默认 seed 是 **2.1.15**，只注册 7 个输入插件（图片 / WIC / AVI / Wave / 模型 / 文字 / 图形），
   **没有 MOV/HEVC 解码器** → 第一次最小验证「216 帧 median 16 ms」是空场景。
2. 注入真机 `C:\ProgramData\aviutl2\Plugin\lwinput.aui2`（25.9 MB，L-SMASH Works）
   + 换 2.1.17 seed 后能解出真实画面，但 seed 缺 `data/` 骨架导致 `FileLogLevel` 写不进去，
   且缺第三方脚本、播放只采到缓存后的 72 ms 轻帧（真实重帧 1379 / 2028 ms）。
   另外 profile 必须删掉 `expectedManifestVersion`（seed 父目录无 `manifest.json`）。

**最终验证必须在真机 2.1.18b 上做**：那里有 `lwinput.aui2` 与 368 个脚本
（工程用到的 25 种自定义效果里 18 种可在内容中找到）。

---

## 5. P1 原型实测（2026-11-20）：收益来自「降分辨率」，不是 GOP

> ⚠️ **本节推翻了 §4 之前的推测**。实测前曾判断「0.92 s GOP 的随机 seek 是主瓶颈」，
> 转码 A/B 证明该判断不成立。以下为修正后的结论。

用真机自带的 `exe_files/QSVEncC/x64/QSVEncC64.exe`（8.38，Intel QSV 硬件编解码）
把 `IMG_2329.MOV` 转成 4 个代理变体，每个变体都用 **32 个不同路径（NTFS 硬链接）**
派生工程，保持宿主缓存键数量一致、单一变量。

| 变体 | 尺寸 / 编码 | GOP | 大小 | PLAY mean | STEP mean | 结论 |
| --- | --- | --- | --- | --- | --- | --- |
| A 基线 | 3840×2160 HEVC 48.6 Mbps | 0.92 s | 207 MB | 496.0 ms | 354.7 ms | — |
| E 4K 全I帧 | 3840×2160 H.264 100 Mbps | 1 | 430 MB | 593.3 ms | 545.5 ms | **反而更慢** |
| H 4K 轻量 | 3840×2160 H.264 5 Mbps | 60 | 21 MB | 601.4 ms | 486.2 ms | **反而更慢** |
| F 1080p 全I帧 | 1920×1080 H.264 56 Mbps | 1 | 240 MB | 254.2 ms | 127.1 ms | 有效但不如长 GOP |
| **G 1080p 长GOP** | 1920×1080 H.264 6.6 Mbps | 60 | **29 MB** | **226.4 ms** | **109.2 ms** | **最优** |

**结论**：全 I 帧 4K 变体慢 20–54%（码率 100 Mbps > 原 48.6），
4K 低码率变体（21 MB / 5 Mbps）也慢 —— **只要像素尺寸不变就没有收益**。
真正的成本是 4K 帧缓冲（31.6 MB/帧）的解码 / 转换 / 上传。
`--gop-len 60 --cqp 32 --output-res 1920x1080 --audio-copy` 是最终参数。

### 5.1 降分辨率必须同步补偿 `拡大率`

代理尺寸变小 → 宿主读到的 `INPUT_INFO` 变成 1920×1080 → 工程里 257 个
`拡大率=50%` 会把画面缩成一半。单对象工程（一个 `動画ファイル` + `標準描画`）像素级 A/B，
预览区 ROI 790×410：

| 组合 | 平均绝对差 | 差异>30 的像素 | 判定 |
| --- | --- | --- | --- |
| 原片 4K + `拡大率=50%` | 0（基准） | — | — |
| 1080p 代理 + `拡大率=50%` | 72.76 | 59.2% | 画面缩成一小块 |
| **1080p 代理 + `拡大率=100%`** | **2.34** | **0.0%** | **几乎逐像素等价** |

并排截图 `video-ab/real-runs/equiv/equiv-compare.png` 可肉眼复核。

### 5.2 P1 原型工具链（`ProxyLayer/host-test/video-ab/make_video_proxy.py`）

纯离线脚本、不改任何 DLL / 语言包 / ini，实现 HitFilm 契约的四段：

```
transcode   QSVEncC 转码 + 生成 .plv.json（原/代理路径、尺寸比、内容指纹）
convert     按 [N.M] 块精确识别视频对象：ファイル → 代理路径，拡大率 ×2，
            并写入 元の動画ファイル / 元の拡大率 / ProxyLayer動画プロキシ
export      生成导出用工程副本（原素材 + 原拡大率）
restore     从元数据重建工程
verify      指纹变化 → STALE，需重新转码
```

| 验收项 | 结果 |
| --- | --- |
| 识别视频对象 | **308 个**（另 9 条 `.MOV` 属 `画像ファイル` / `音声波形表示`，正确跳过） |
| `ファイル` 重定向 | 308 行 → **32 个不同代理路径**（硬链接，物理仅一份 29 MB） |
| `拡大率` 补偿 | 308 行 ×2，**只作用于视频对象** |
| export / restore | **逐字节等于原工程**（795,417 B），3 个元数据项残留 0 |
| 内容指纹 | 记录/现值一致 → VALID |
| 同批次 A vs J2 | PLAY **473.4 → 204.6 ms（56.8%）**；STEP **272.5 → 118.6 ms（56.5%）** |
| 帧推进 | 17 → 41 帧（PLAY）、41 → 73 帧（STEP） |

> **踩坑**：第一版工具把 308 个对象全指向**同一个**代理路径，比 32 个不同路径慢约 30%
> （推断宿主按文件串行化解码 / 缓存锁竞争）。必须「每个原始路径对应一个硬链接」。

### 5.3 导出硬闸（P1 原型形态）

`plugin2.h:734` 的原文是「編集が出来ない場合(出力中やドラッグ編集中等)に失敗します」——
输出中调用 `call_edit_section()` 会**失败**，并非「明确禁止」；头文件里真正写
「利用出来ません」的是事件回调(`:1201`)与 `RegisterPlugin` 内(`:726`)。
因此 P1 采用**导出用工程副本**：输出前打开 `*.export.aup2`（与原工程逐字节相同）→ 无损。
自动切换在 P2 改走 **A′ 路线**（见 §5.4）：在 F9 到达、宿主仍是 `EDIT_STATE_EDIT`
时把工程批量还原成原始素材，输出结束后自动切回代理，**不需要自定义输入插件**。
原先核对过的 `register_input_plugin()` / `lwinput.aui2` 转发 /
`FLAG_TIME_TO_FRAME` 等零件暂时不用，保留为后续可选方案。

### 5.4 P2 / A′：导出前自动还原工程（真机四轮验证）

**为什么图片不需要拦截、视频需要**：图片代理是「渲染时换数据源」——工程零改动，
滤镜逐帧读 `get_edit_state()` 即可回 L0（`ProxyLayer.cpp` 里一行 `if (saving) div=1`）。
视频代理是「工程里换了文件」——P1 改了 `ファイル` 与 `拡大率` ×2，导出必须写回，
而输出中 `call_edit_section()` 会失败，所以必须抢在输出开始前的时间窗。

**探针（真机 2.1.18b，2026-11-20）**：隔离 DLL 在 `WM_KEYDOWN VK_F9` 到达 UI 线程时
读到 `EDIT_STATE_EDIT(0)`，`call_edit_section()` 返回 1、回调执行、`EDIT_SECTION::info`
可用 ⇒ 时间窗成立。报告见工作区
`ProxyLayer/host-test/p2-probe/P2_PROBE_REPORT.md`（仓库外）。
真机只加载 `module.ini` 里登记 `trust=1` 的 `.aux2`，探针临时登记后已逐字节恢复。

**四轮迭代（每轮都临时替换真机 DLL、跑完逐字节恢复 + SHA256 校验）**：

| 轮次 | 结果 | 判定 |
| --- | --- | --- |
| 1 | `found=0` | 未知原因，加诊断日志 |
| 2 | `objects=1 video=1 file=1 scale=1`、`metaFile=0 metaScale=0` | **宿主加载 `.aup2` 时丢弃未知键**，`元の動画ファイル` / `元の拡大率` 到不了 SDK |
| 3 | 改为直接解析工程文本：`projectMeta ok=1 total=1`、`found=1 changed=1`（16 ms） | 识别通道打通 |
| 4 | `readback file=1 scale=1`、`verified=1 mismatch=0 changed=1` | 写回**确实落地**，不只是 API 返回 true |
| 5 | 3 帧短工程双变体真导出，两个 AVI **逐字节一致** | 导出无损 + 输出结束自动切回代理同时验证 |

**第 5 轮决定性数据**（内置 `AVIファイル出力`，`output_file()` headless 触发，
输出路径由标记文件精确指定、150 MB 硬保护，没有生成大 AVI）：

```
control    sha256=1512727C2FA0CD3532FE99BB16ABD6D86175B374055A40042BB97CAE57A31FF60  size=18675468
experiment sha256=1512727C2FA0CD3532FE99BB16ABD6D86175B374055A40042BB97CAE57A31FF60  size=18675468
BYTE-IDENTICAL
```

对照组 `found=0`（F9 完全 no-op）；实验组
`output_file -> 1` → `EDIT_STATE_SAVE observed` →
`re-apply verified=1 mismatch=0 changed=1` → `re-applied proxy on 1 object(s)`。

**v2 识别通道**：`EDIT_SECTION::get_project_file(g_edit)` →
`PROJECT_FILE::get_project_file_path()`（`plugin2.h:1001`）拿到工程路径，
插件直接读 UTF-8 `.aup2` 文本，按 `[scene.N]` / `[N]` / `[N.M]` 解析
`layer` / `frame` / `ファイル` / `元の動画ファイル` / `拡大率` / `元の拡大率`，
按 `(layer, frame)` 用 `find_object()` 定位对象写回。拿到的是**用户真实原素材路径**
（优于 sidecar 里的沙箱副本）。无元数据的普通工程 `found=0`，F9 完全 no-op。

**当前状态（不宣称完成）**：F9 拦截 → 全场景还原 → SDK 读回一致的闭环已真机验证；
以下仍未实跑，列为下一阶段验收项。

### 仍待解决的硬问题（P2）

A′ 走「导出时读原文件」，下列问题在**导出路径**上自动消失（代理只用于预览）：

- 音频：`--audio-copy` 保留 AAC 48 kHz/2ch，但代理音频短 3072 samples ≈ 64 ms；
  导出读原文件 ⇒ 无损，预览用代理音轨可接受。
- VFR：原片与代理均 2141 帧、最大映射误差 1 帧、平均 0.0972、不单调累积
  （`host-test/video-ab/vfr/vfr_report.md`）；导出读原文件 ⇒ 无需帧号映射。
- 元数据轨：4 条 `mebx` 全丢（`tracks_report.md`）；A′ 导出读原文件 ⇒ 无影响。
- 旋转 / 色彩：`tkhd` 180° 矩阵两文件逐字节相同；代理丢 `colr`(BT.709)。
  导出读原文件 ⇒ 无损；预览可能有轻微色偏，属预览-only 差异。
- 失效粒度：一个素材被多个对象以不同 `再生位置` 切片段使用，指纹按「原文件」计算（已实现）。

**已验证**：真机 3 帧短工程导出的逐字节一致性、输出结束
`CHANGE_EDIT_STATE` → 自动切回代理、写后读回校验。

**仍未实跑（不宣称全部场景完成）**：

- 菜单点「ファイル出力」的路径（`WH_GETMESSAGE` 抓不到 `WM_COMMAND`，需补
  `WH_CALLWNDPROC`）；目前覆盖 F9。
- `aps.aup2` 全量 308 个对象 / 2 场景的批量写入耗时、撤销栈合并、多场景切换。
- 取消导出时的 120 s 超时回滚（逻辑已实现，未真机跑）。
- 工程在宿主内被改过但未保存时，磁盘文本可能与内存状态不同步。
- 宿主中途重启后需重新转换（切回代理依赖进程内缓存）。

---

## 6. 里程碑状态

- **P0（已完成）**：真机 A/B，瓶颈归属 ≥ 70% 落在视频对象。**实测 79–92%，通过。**
- **P1（本轮完成）**：转码链路、`拡大率` 补偿、可逆工程派生、导出用工程副本。
  **同批次 56.5–56.8% 提速、逐像素等价、还原逐字节一致，通过。**
- **P2（核心闭环已验证）**：A′ 导出前自动还原工程，五轮真机通过；3 帧短工程双变体
  导出 **逐字节一致（18,675,468 B）**、输出结束自动切回代理已验证。
  剩余：菜单路径、`aps.aup2` 全量 308 对象实测、未保存工程的文本同步。
- **P3**：并发路数扩展（10 → 79）与内存/句柄配额、UI 开关与进度提示。

### 优先级建议

两个方向针对不同工程、互不替代：

| 工程 | 瓶颈 | 优先方向 |
| --- | --- | --- |
| 寄明月 PV（图片 + 36 个 `シーン`） | 次合成展开，整帧 1608 ms，插件仅 0.18% | `PRERENDER.md` |
| `aps.aup2`（309 视频，`シーン`=0） | 视频对象 79–92% | 本文 |

若以「让更多用户立刻受益」为准，视频工程的绝对卡顿（2 fps）比 PV 更严重，
且素材规格单一（4K60 iPhone MOV），**建议先做视频代理 P1**。

---

## 7. 改动边界

**P1（2026-11-20 早间）**：未改任何插件代码 / DLL / 语言包 / ini / Release。新增的都是
隔离目录里的测试资产 `ProxyLayer/host-test/video-ab/`：

- `make_video_proxy.py` — P1 原型工具链（transcode / convert / export / restore / verify）
- `real-host-ab.ps1` + `analyze_real.py` — 真机 A/B 采集与分析
- `assets/` — 4 个代理变体、32×N 个 NTFS 硬链接、`.plv.json` sidecar
- `equiv/` — 单对象画面等价工程与并排截图
- `real-runs/` — 各批次 manifest、日志切片、预览截图

**P2 / A′（2026-11-20 ~ 21）**：改动进入正式插件 `src/ProxyLayer.cpp`
（A′ 导出硬闸 + 标记门控的 headless 导出测试分支），发布为 **v0.3.7**。
语言包、ini、图片代理路径均未改。新增测试资产在
`ProxyLayer/host-test/p2-probe/` 与 `.../video-ab/export-equiv/`：

- `P2ExportProbe.cpp` / `build_p2probe.sh` / `run-probe.ps1` — F9 时序与写锁探针
- `run-a-prime.ps1` + `a-prime-run-1..4.log` — 四轮还原验证
- `run-export-equiv.ps1` + `export-equiv/` — 3 帧短工程与双变体真导出对比
- `P2_PROBE_REPORT.md` / `A_PRIME_IMPLEMENTATION.md` — 报告与实现说明

五轮真机测试都只临时替换真机 `ProxyLayer.aux2`，`finally` 里从备份逐字节恢复并
做 SHA256 校验（`19CB4078…A57E`）；探针用的 `module.ini` 信任登记同样逐字节恢复。
用户工程 `aps.aup2` 与 `IMG_2329.MOV` 全程只读、mtime 未变，宿主进程全部退出。

---

## 8. P3-2 阶段 1：插件内生成视频代理（2026-11-27，真机验证）

### 8.1 目标与边界

目标（交接文档 §5）：菜单命令「生成视频代理（当前工程）」把视频代理从
「手动跑 Tools/ 脚本 + 派生工程 + 重新打开」变成插件内一键生成。
**阶段 1 只做「扫描 + 后台转码 + 产物落盘」，不改工程**——在线改
`ファイル`/`拡大率` 是阶段 2（与阶段 3 的映射文件消费一起验证）。

### 8.2 实现（`src/ProxyLayer.cpp` VPG 块，约 460 行）

| 环节 | 机制 |
| --- | --- |
| 触发 | 编辑菜单 `ProxyLayer\動画プロキシを生成（この工程）`（`menu.vpgen`，三包 17 键）→ `PostMessage(WM_APP+3)` 延迟到 edit callback 之外（`OnMenuAutoProxy` 模式） |
| 扫描 | UI 线程全场景（`VPForAllScenes` 模式：`enum_scene_name` + `select_scene` + 每场景一次 `CallEditSection`），收集 `動画ファイル` 的 `ファイル`、標準描画 `拡大率`、`(scene, layer, start_frame)`；按解析后绝对路径大小写不敏感去重 |
| 转码 | `std::thread` 只做 `CreateProcess`；命令与 P1 逐字一致（`--avhw -i … -o … -c h264 --gop-len 60 --cqp 32 --output-res … --audio-copy`）；目标尺寸纵横比保持、偶数取整、上限 1920x1080；输出 `<源目录>\<stem>.proxy.mp4` |
| 产物 | P1 兼容 sidecar `<stem>.plv.json`（10 字段同 P1，`make_video_proxy.py verify` 直接 VALID）；插件私有映射 `proxy-vpmap-<工程路径FNV哈希>.txt`（`src`/`obj` 行 = 阶段 2/3 的数据源） |
| 后端 | `auto/qsvencc/nvenc/ffmpeg` 复用 `FindEncoderExe()` 与 `proxy-encoder.txt`；`custom` 拒绝（无模板 UI）；源 ≤ 代理分辨率 skip；已有有效产物 reuse |

### 8.3 真机三轮与两次修复

| 轮次 | 现象 | 根因与修复 |
| --- | --- | --- |
| 1 | 宿主启动 16 s 后崩溃 | WER `c0000005 @ aviutl2.exe+0x21db30`：后台线程轮询 `get_edit_state()`。实测 **EDIT_HANDLE 方法一律禁止后台线程调用**（与 `call_edit_section_param` +0x215c50 同类）。修复：后台线程零宿主 API；状态等待改 UI 线程 `WM_TIMER` 重试（1 s × 30） |
| 2 | `found=0, project=(unsaved)` | 宿主日志：`19:09:40` 插件派发 → `19:09:50` 宿主才 `parseCommandLine` 加载工程 → 扫描抢跑。修复：标记驱动流程等待 `OnProjectLoad` tick（原子量，不调宿主 API）+ 5 s 稳定期 |
| 3 | **全链路通过** | `found=1`（15 ms）→ QSVEncC `exit=0`（15,641 ms）→ `VPG[done]: sources=1 ok=1 reuse=0 skipped=0 failed=0 dur=15688ms` |

### 8.4 等价性证据（插件产物 vs P1 工具链）

- `seed.proxy.mp4`（插件在宿主内转码，30,287,891 B）SHA256
  `233fe9ca34473e1f6faceb53c6be726480c594421241632465cced5ef32e382b`
  = P1 真机验证过的 `proxy-1080-gop.mp4`，**逐字节一致**；
- sidecar `original_fingerprint` `37bce3a8121d88cd43fecb2c` 与 Python 按同一
  P1 算法重算值逐字一致（C++ SHA-256 移植正确，离线 harness 另有 FIPS 向量
  `ba7816bf…` OK）；
- `make_video_proxy.py verify` 对插件写的 sidecar 输出 **VALID**；
- 映射文件 obj 行 `obj\t0\t1\t0\t<seed.MOV>\t50.000`——scene/layer/frame/
  原拡大率齐备。

### 8.5 未做与限制（不宣称完成）

- ~~在线改工程（阶段 2）与映射文件消费（阶段 3）未实现~~ → **已于 2026-11-28
  实现并端到端验证，见 §9**；
- 多源/多场景批量（如 aps.aup2 32 源 308 对象）未实测，只验证 1 源 1 场景；
- 源目录只读时回退 `<工程目录>\ProxyLayerProxy\` 已实现但未真机触发；
- NVEncC / ffmpeg 在插件内未实跑（同 §6 边界）；
- 新增测试资产在隔离目录 `host-test/p3-probe/`（脚本、沙箱、日志、离线
  harness）；真机 DLL 每轮逐字节恢复（`19CB4078…A57E`），用户工程与
  `IMG_2329.MOV` 只读、mtime 未变。

---

## 9. P3-2 阶段 2+3：在线改工程 + 映射文件硬闸（2026-11-28，真机端到端验证）

### 9.1 机制

| 环节 | 实现 |
| --- | --- |
| 触发 | 转码 worker 收尾把结果存入全局并 `PostMessage(WM_APP+4)`；UI 线程 `RunVideoProxyApply()` 消化（pending 标记防止新一轮生成清掉数据） |
| 在线改写 | 逐场景 `CallEditSection`：`set_object_item_value(o, 動画ファイル, ファイル, 代理)` + `set_object_item_value(o, 標準描画, 拡大率, 原値×ratio)`（复刻 A′ `VPApplyThunk`：写前校验对象 `ファイル` 仍等于扫描原值 → 防转码期间用户改动导致的错位；写后 SDK 读回验证；`set_edited_state()` 标脏） |
| 映射文件（阶段 3） | `VPReadProjectMeta()` **映射文件优先**：`proxy-vpmap-<工程路径FNV哈希>.txt` 的 `src` 行（orig→proxy、`owxph`/`pwxph` 算 ratio）× `obj` 行（scene/layer/frame/origFile/origScale）还原出与 P1 元数据行同构的记录；缺失/为空时兜底磁盘工程文本（P1 离线转换工程不受影响）。日志以 `meta=mapfile` / `meta=projecttext` 区分来源 |
| F9 硬闸 | `VideoProxyOnF9()` 链路零改动——只是它的数据源从「磁盘文本」变成「映射文件优先」。还原值 = obj 行原值；输出结束的自动切回用进程内 `g_vp_by_scene` 缓存（A′ 原机制） |

**为什么阶段 2 必须连着阶段 3 做**：在线改完工程后，磁盘文本没有（也不会有）
`元の動画ファイル` 行（宿主丢弃未知 item，插件也刻意不再写它们）——若
`VPReadProjectMeta` 不改，F9 会 `found=0` 完全 no-op，导出将静默使用代理
（画质损失）。映射文件就是替代的持久化通道。

### 9.2 端到端真机验证（`host-test/p3-probe/run-vpgen-export.ps1`，双变体）

- control：工程原样（映射文件已删）→ F9 → `meta=projecttext recs=0` →
  `F9 gate restored 0 object(s)`（no-op）→ 原素材导出 18,675,468 B。
- experiment：插件自动生成（**reuse 分支** 78 ms）→
  `VPG[apply]: done recs=1 changed=1 verified=1 mismatch=0`（在线改工程，写后
  读回一致）→ F9 → `meta=mapfile recs=1` →
  `VideoProxy[apply]: restore verified=1 mismatch=0 changed=1` →
  `F9 gate restored 1 object(s) in 15 ms` → `output_file -> 1` →
  `EDIT_STATE_SAVE observed` → 输出结束
  `re-apply verified=1 mismatch=0 changed=1`（自动切回代理）。
- **逐字节对比**：
  ```
  control    sha256=1512727C2FA0CD3532FE99BB16ABD6D86175B374055A40042BB97CAE57A31FF60 size=18675468
  experiment sha256=1512727C2FA0CD3532FE99BB16ABD6D86175B374055A40042BB97CAE57A31FF60 size=18675468
  BYTE-IDENTICAL: export frames are identical
  ```
  且该哈希与 2026-11-21 A′ 第五轮验证的控制组 AVI **逐字节相同**——
  在线转换 → 还原 → 导出的产物与历史验证基线一致。

### 9.3 过程记录

第 1 轮双变体均无产物：测试脚本把 `proxy-vpgen.on` / `proxy-vpexport.on`
放在宿主启动**之后**写入，而插件只在 `RegisterPlugin()` 读一次标记武装
测试线程（`run-export-equiv.ps1` 原版是 `Start-Process` 前写入）。
修正为启动前写入 + 重跑即全通过。环境每轮逐字节恢复
（`19CB4078…A57E`），用户工程与 `IMG_2329.MOV` mtime 未变。

### 9.4 未做与限制

- 多源/多场景批量（aps.aup2 的 32 源 308 对象）未实测；
- NVEncC / ffmpeg 插件内未实跑；`custom` 拒绝；
- 源目录只读的回退目录未真机触发；
- 映射文件是插件私有数据：删除它（或换机器）后，在线转换过的工程在 F9 时
  `meta=projecttext recs=0` → no-op → 导出会用代理（预览态保存的工程才有
  此风险；正常导出态工程不受影响）。后续可考虑把映射并入 sidecar 目录。

---

## 10. B 线加固（2026-11-29）：批量 fanout + 重入修复 + 120 s 回滚

### 10.1 每对象硬链接 fanout

P1 实测：多个对象共享一个代理路径会让宿主串行化 per-file 解码器
（32 对象场景慢约 30%）。B2 起，转码 worker 为每个对象创建
`<stem>.proxy-NN.mp4` NTFS 硬链接（与 canonical 同 inode，物理单份）：

- 16 对象实测：`seed.proxy-00..15.mp4` 各 30,287,891 B，link count 17
  （16 fanout + 1 canonical）；mtime 继承 canonical（硬链接特性）；
- NN 按 canonical 分配、扫描顺序决定 → 重跑同名；
- 硬链接创建失败 → 回退 canonical 路径并记录（`VPG[fanout]` 日志）；
- 映射 obj 行第 7 列 = 每对象路径，`VPGReadMapFile` 优先采用
  （文件仍存在时），否则回退 src 行 canonical —— 同时兼容 5 列旧格式。

### 10.2 重入漏洞与合并语义

v0.3.9 的一个真实漏洞：转换过的工程再点「生成视频代理」→ 已代理对象被
skip 分支跳过（分辨率已 ≤ 代理档）→ `ok+reuse=0` → 但 map 会被**空内容
覆盖** → F9 硬闸 `found=0` no-op → 之后导出静默使用代理（画质损失）。

修复：`VPGWriteMapFile` 改为**合并写入** —— 按 (scene, layer, frame) 键
携带旧 obj 行与其 src 行（`carried=N` 日志）。离线 harness 三场景
（`vpg_merge_test.cpp`，函数按大括号配平从源码原样提取）：

| 场景 | 结果 |
| --- | --- |
| S1 全新写入（1 src + 2 obj，fanout 列） | obj 行 7 列、读回 `proxyFile=seed.proxy-00.mp4`、`proxyScale=100.000` |
| S2 双击模拟（全 skip，fresh 为空） | `carried=2`，src/obj 行完整保留 |
| S3 混合（1 fresh + 1 旧同源对象行） | `recs=2, carried=1` —— 修复了初版的文件级抑制误杀同源多对象行的问题 |

### 10.3 B1/B2 批量真机（16 对象，1 场景）

| 指标 | B1（v0.3.9 代码） | B2（fanout 代码） |
| --- | --- | --- |
| scan | `found=16 uniqueSources=1`（0 ms） | 同 |
| 转码 | reuse 94 ms | reuse 63 ms |
| apply | `verified=16 mismatch=0`（0 ms） | 同，读写长度 89（独立路径） |
| F9 还原 | `verified=16`（15 ms） | 同 |
| re-apply | `verified=16` | 同（wroteLen=89） |
| 双变体导出 | BYTE-IDENTICAL `1512727C…FF60` | BYTE-IDENTICAL 同哈希 |

### 10.4 B3：120 s 取消回滚（交接文档未做项 3，首次真机验证）

F9 还原 → ESC 取消导出对话框（不触发输出）→ 120 s 后周期 tick 触发：

```
VideoProxy[export]: no output within 120s -> rolling back
VideoProxy[apply]: re-apply verified=1 mismatch=0 changed=1
VideoProxy[export]: rolled back 1 object(s)
（第二次 F9）
VideoProxy[export]: F9 gate restored 1 object(s) in 0 ms
```

回滚切回代理态且硬闸重新武装；宿主全程存活。

### 10.5 仍未做

- aps.aup2 级别批量（32 源 308 对象）未实测（用户工程只读）；
- NVEncC / ffmpeg / custom 在插件内未实跑；
- 只读源目录的 `<工程目录>\ProxyLayerProxy\` 回退未真机触发；
- 真机双击重入场景由 harness 覆盖（真机未重复派发两次生成）；
- map 为插件私有数据：删除后在线转换的工程 F9 退化为 no-op（§9.4）。
