# 转换器与渲染器对齐路线图（对比 Navisworks）

日期：2026-12-05。范围：`fbx2fvm`（转换）与 `fvm_viewer`（GPU 驱动渲染）
在约 310k FBX 实例、静态为主场景下，如何对齐 Navisworks 的显示与调度能力。
实现细节的唯一事实源是 `ARCHITECTURE.md`；本文只记录**现状、差距与优先级**。
测量证据在 `BENCHMARK.md`；外部资料在 `NAVISWORKS_PIPELINE.md` /
`NAVISWORKS_RESEARCH.md`。

## 1. 现状与能力矩阵

### 1.1 管线阶段对照

| Navisworks 阶段 | 本实现 | 状态 |
|---|---|---|
| 准备（细分、清理、拆分） | `fbx2fvm` 抽取 + 退化剔除 + 绕序统一 + 量化 + 索引去重 + 连通分量/空间拆分（`ARCHITECTURE §6`） | 已对齐（分量拆分默认关，按资产开启） |
| 加载（流式、异步 IO） | mmap 零拷贝整文件（`ARCHITECTURE §3.3`） | 本地快速路径；out-of-core 未做 |
| 扁平化（实例列表、BVH） | 扁平实例表 + 物理 Cell 网格 + Morton + tile 表（`ARCHITECTURE §6`） | 已对齐；无 R-tree 层级 |
| 剔除——视锥 | GPU 两阶段：tile AABB 预 pass + 逐实例 pass（`ARCHITECTURE §8`） | 已对齐 |
| 剔除——优先级/预算 | P=f(D,A,V) 调度 + GPU-draw AIMD + target fps 死区（`ARCHITECTURE §9/§10`） | 已对齐 |
| 剔除——遮挡 | GPU Hi-Z 最大深度金字塔 + per-tile 代理盒；默认开启（`ARCHITECTURE §5.4`） | 部分对齐；10M 保守收益约 6%，稀疏构件 bbox 级收益有限 |
| 简化（VBO 池） | 单次 `glMultiDrawElementsIndirect`（`ARCHITECTURE §8`） | 已超越 |
| 顶点（烘焙变换） | `gl_BaseInstance` + 顶点着色器反量化 | 已超越 |
| 交互（选择/隐藏/属性） | 1x1 pick FBO、单实例隐藏、扁平属性、多选掩码 + 隔离 + 近似框选 + 子树选择 | 已对齐（框选为 AABB 中心近似，精确像素框选见 §2） |

### 1.2 能力矩阵

| 能力 | Navisworks | fbxViewer 现状 | 差距 / 行动 |
|---|---|---|---|
| 场景扁平化 | 语义树与渲染结构分离 | 节点 → 扁平实例表；属性树保留 CPU 侧 | 已对齐 |
| 实例化 / 去重 | 转换时“合并重复项” | 量化内容哈希 + 逐字节比较去重 | 已对齐 |
| 逐实例空间数据 | 每实例 bbox + R-tree | 物理 Cell + Morton + 每 tile AABB/代理盒 | 已对齐；层级索引为可选 |
| 视锥剔除 | CPU BVH 遍历 | GPU tile + 实例两阶段 | 已对齐 |
| 帧预算 | 期望 fps 的优先级遍历 | P=f(D,A,V) + AIMD + 遮挡排序回流 + 交互 LOD 代理 | 已对齐；见 §2 已落地行 |
| 遮挡剔除 | CPU 软件光栅化，最高 3x | GPU Hi-Z + 代理盒；默认开；10M 保守收益约 6% 实例 / 5% 帧时 | 部分对齐；稀疏构件收益有限 |
| 逐实例颜色/透明度 | 逐构件颜色、透明度覆盖 | RGBA8/实例；默认不透明渲染，`--alpha-blend` 为近似混合（无排序） | 部分对齐；排序透明为 P2 |
| 光照与显示模式 | 完整/着色/着色加边/线框/单色 | PBR GGX + ACES + gamma + SSAO；着色/线框/单色/特征边 | 着色质量超越；模式已对齐（见 §2） |
| draw 合批 | CPU VBO 合并并烘焙顶点 | 1 次主 MDI + 可选 1 次代理 MDI | 已超越 |
| 渐进式显示 | 导航降细节、静止回填 | 优先级流入预算 + 交互代理降载 + 静止全量恢复 | 已对齐 |
| 加载 | 懒加载块、预测性 IO | 整文件 mmap | 本地快；out-of-core 缺 |
| 属性 | 64 KB 块、遍历顺序 | 属性 blob 随 tile 序置换；source_mesh 自检 | 已对齐；分页就绪 |
| 选择/隐藏/隔离 | 树语义、隔离集、多选 | 多选掩码、隔离、隐藏、单实例 pick、Shift+LMB 近似框选、SceneGraph 子树 S/H/Iso | 逐点多选/隔离/子树已对齐；精确像素框选仍缺 |
| 剖切/测量/碰撞 | 产品功能 | 无 | 超出渲染器范围；剖切列 P2 |

## 2. 差距清单（P0/P1/P2）

| 优先级 | 差距 | 现状 | 落地要点 | 依赖 |
|---|---|---|---|---|
| **P0** | **着色加边** —— 已落地（第 33 轮） | 转换器按位置邻接抽取边界/非流形/折痕（>30°）边 → 可选 FVM section `kind=13`（`u32` 对，几何区间在 `GeometryEntry.pad0/pad1`）；cull 对 `[G..2G)` 边命令做同样的 `atomicMax`；主 MDI 后追加 `GL_LINES` pass（独立 edgeVao、同一反量化、`gl_BaseInstance` 复用、深度写入关闭） | 边不写深度 ⇒ 所有基线深度哈希不变；`--edges` 默认关 | 无格式破坏；详见 `BENCHMARK §40` |
| **P0** | **抗锯齿（MSAA）** —— 已落地（第 34 轮） | `--msaa` 请求 `traits->samples`（默认 8，`--msaa-samples` 可调），驱动在 swap 时 resolve；拾取为独立 1x1 FBO 不受影响 | MSAA 活跃时**强制关闭 Hi-Z**（blit resolve 的样本选择不保证保守，实测多剔 1 tile）与 `--frame-hash`（多采样深度不可逐位比较）；stress_310k 8x 仍 60 fps，1M 管网因 Hi-Z 关闭降至 41.5 fps——MSAA 感知的 compute resolve 是后续优化 | 无格式改动；详见 `BENCHMARK §41` |
| **P0** | **V 项遮挡回流** —— 已落地（第 26 轮） | Hi-Z `tileVisible` 经 8 槽 staging 环（WGL 解析 `glCopyBufferSubData`）非阻塞回流；调度两趟遍历，mask!=0 先、mask==0 后 | **只重排不丢弃**，回填始终覆盖全模型；导航期 V 项仍由视锥优先级 0 覆盖；allVisible 短路帧掩码全零只损失一次排序 | 无格式改动；详见 `BENCHMARK §33` |
| **P0** | **渲染级降载** —— 已落地（第 27 轮，第 129 轮阈值 50 px） | 交互帧（idle<300 ms）低于 `--lod-proxy-px`（默认 50.0）的实例路由到共享代理列表，第二条 MDI 绘制单位立方体；静止帧恢复全量 | 降精度不减内容；`renderPick` 永不降级；静止图像位级不变（`--frame-hash` 同哈希） | 无格式改动；详见 `BENCHMARK §34`/§137 |
| **P1** | 显示模式切换 —— 已落地（第 35 轮） | `gpu::DisplayMode`：Shaded / Wireframe（`glPolygonMode GL_LINE`）/ Mono（`uMono` 中性 albedo）；`--display` + HUD 单选；特征边为独立叠加开关 | 纯输出端状态：不改 FVM、剔除与调度；线框自动跳过特征边叠加 | 无格式改动；详见 `BENCHMARK §42` |
| **P1** | 多选 / 选择集 / 隔离 —— 已落地（第 36 轮 + 第 39/43/69 轮） | per-instance uint 掩码 SSBO（binding 11）；点击替换、Ctrl+点击切换、`I` 隔离、`C` 清空、`H` 隐藏选中；Shift+LMB **精确像素框选**（全窗口 id buffer + 子区读回，>512x512 回退中心近似）；SceneGraph 子树 S/H/Iso；`--isolate-test`/`--box-select-test` 门禁 | 选择集持久化仍开放 | 详见 `BENCHMARK §43/§82` |
| **P1** | SSAO / 环境光遮蔽 —— 已落地（第 37 轮） | 深度-only：`ssao.comp.glsl` 重建世界坐标/法线，8 样本 R8 AO；全屏三角形以 `DST_COLOR/ ZERO` 乘到帧缓冲（无离屏颜色）；`captureDepth` 与 Hi-Z 共用深度拷贝；`--ssao`、`--ssao-radius`（默认 0.6 m） | 世界半径按 `r*pixelScale/d` 换算像素，近强远淡；MSAA 下关闭；`--ssao-test` 门禁 | 详见 `BENCHMARK §44` |
| **P1** | 逐面材质 / 纹理（完整渲染模式） —— 已落地 | 转换器按 `face_material` 拆片并写材质表；UV + 材质 + 纹理 section（18–22）；WIC 解码内嵌/外链 PNG/JPEG 并写纹理表（第 67 轮）；RGBA8/zlib/BC1/BC7、mipmap、双池、逐层 LRU、VRAM 预算、UV slab 驻留全部接通；dedup 键含 UV | 只取 base-color/diffuse 贴图；UV set 0；转换侧未做 BC 压缩 | 见 `BENCHMARK §80` |
| **P1** | 大网格拆分 | 已落地（2026-12-10）：`--manifold-split` 先按共享位置拆连通分量，再跑 `--split-tris` 八叉树；`--manifold-min-tris`/`--manifold-max-pieces` 控制碎片 | 分量与源网格共用实例变换，tile AABB 并集不变；收益仅在逐实例视锥剔除。若要让 tile AABB 变紧，需把分量质心烘焙进实例平移（未来项） | 见 `BENCHMARK §77`；默认关闭，输出逐字节不变 |
| **P1** | 预测性 IO / out-of-core | 整文件 mmap；无按需分页、无轨道预测 | 几何/属性已按 tile 序落盘；差分段容器 + 轨道预测（下一视角 tile 提前 IO） | 需目标 GPU 内存上限场景验证 |
| **P1** | **`--target-fps` 默认 60** —— 已落地（第 25 轮） | 默认 60；死区 = `0.78/0.63 × 1000/fps`，60 fps 精确复现旧 13.0/10.5 ms | 帧时 AIMD 退役；`--no-target-fps`/`--target-fps 0` 回退固定死区 | 无结构改动；见 `BENCHMARK §32` |
| **P2** | 排序透明 | 已落地：两趟绘制（第 42 轮）+ 逐实例远到近 GPU 排序（第 65 轮，512 条/几何上限）；alpha = 实例×材质×三色×贴图 | >512 可见实例的透明几何退化为 compact 顺序；救援段仍不排序 | 见 `BENCHMARK §51/§78` |
| **P2** | 剖切（Section planes） | 已落地（第 66 轮）：轴对齐剖切面（X/Y/Z + value + invert），fragment discard + cull 实例球剔除；`--clip-axis/--clip-value/--clip-invert` + HUD | 任意法线平面仍开放；pick/属性不受影响 | 见 `BENCHMARK §79` |
| **P2** | 背景 / 雾 / 光源控制 —— 已落地 | `--bg`、`--light-dir/--light-intensity`；距离雾 `--fog <start> <end>` + `--fog-color`（第 66 轮）；HUD 提供取色器/滑杆 | 纯 cosmetic：雾不改变深度哈希，剖切会改变 | 详见 `BENCHMARK §45/§79` |
| **P2** | 驱逐不回收显存 | 部分解决：实例 SSBO chunk 池 LRU、几何 slab chunk LRU（含 UV 槽位）、纹理逐层 LRU 均按 VRAM 预算回收；显式 slab 仍以最大 chunk 定槽 | 单几何内部 submesh 分片未做；tile 级颜色/属性 out-of-core 仍开放 | 预算路径已验证（BENCHMARK §94） |

排序依据：视觉影响优先（边线/AA > 显示模式/交互语义 > 工作量或收益未证实项）；
已落地行保留在表中仅用于状态追踪，不再重复立项。

## 3. 已落地条目索引

| 条目 | 轮次 | 证据 |
|---|---|---|
| FVM v3 / mmap 零拷贝 / 8 槽 fence 环 / 1x1 拾取 | 第 1–2 轮 | `BENCHMARK §4/§5/§6` |
| 空间 tile + 两阶段 GPU 剔除 | 第 3 轮 | `BENCHMARK §9` |
| `fbx_direct` 基线 + 面错乱三根因 | 第 4 轮 | `BENCHMARK §10/§6.4` |
| glm/ImGui HUD；CPU 遮挡（后删） | 第 5 轮 | `BENCHMARK §11` |
| profile/signals + Taskflow 并行 | 第 6 轮 | `BENCHMARK §12` |
| 物理 Cell 分桶 / 网格整形 / 逐实例颜色 / 随视点调度 | 第 7 轮 | `BENCHMARK §13/§14` |
| 几何去重 / 属性 blob 重排 / 交互不降内容 | 第 8 轮 | `BENCHMARK §15` |
| 遮挡旁路与遮挡感知调度（CPU 路径后删） | 第 9 轮 | `BENCHMARK §16` |
| GPU Hi-Z | 第 10 轮 | `BENCHMARK §17` |
| 激活掩码 1024 上限修复 | 第 11 轮 | `BENCHMARK §18` |
| `--tile-size auto` | 第 12 轮 | `BENCHMARK §19` |
| per-tile 遮挡代理盒 | 第 13 轮 | `BENCHMARK §20` |
| 精简资产集 + 深度哈希协议 | 第 14 轮 | `BENCHMARK §21` |
| Hi-Z 默认开 / CPU 遮挡停用 | 第 15 轮 | `BENCHMARK §22` |
| `--motion-test` 调度遥测 | 第 16 轮 | `BENCHMARK §23` |
| GPU-draw AIMD | 第 17 轮 | `BENCHMARK §24` |
| LOD 可行性探测 | 第 18 轮 | `BENCHMARK §25` |
| GPU 侧 LOD 分类 + `vs=` 度量 | 第 19 轮 | `BENCHMARK §26` |
| Hi-Z 三缺陷修正（3x3/运动挂起/相位吸附） | 第 20 轮 | `BENCHMARK §27` |
| 删除 CPU 遮挡 + 活跃集驱逐 | 第 21 轮 | `BENCHMARK §28` |
| 预算中位数 / 冷却 / 自适应钳制 | 第 22 轮 | `BENCHMARK §29` |
| features.h + feature bus + controller/telemetry 解耦 | 第 23 轮 | `BENCHMARK §30` |
| PBR（GGX+ACES+gamma） | 轮次未标（aa8dd7a） | 无专节；实现见 `ARCHITECTURE §5.3` |
| PUSH 即拾取设 pivot | 未标轮次（约第 24 轮） | `BENCHMARK §31` |
| target fps 默认 60：死区换算 | 第 25 轮 | `BENCHMARK §32` |
| tileVisible 回流调度（V 项） | 第 26 轮 | `BENCHMARK §33` |
| 交互期 LOD 代理降载；legacy 激活 SSBO 修复 | 第 27 轮 | `BENCHMARK §34` |
| 空间 AABB 全链修复（tile/代理/排序 + 实例视锥球） | 第 28 轮 | `BENCHMARK §35` |
| 相机/输入重做（按下即 pivot、点击才选中、光标缩放） | 第 29 轮 | `BENCHMARK §36` |
| 地下管网资产（Dordrecht IFC 4.3 + 合成管网 359k/1m） | 第 30 轮 | `MODEL_CATALOG` |
| 双侧渲染默认 / 闭合网格朝外定向 / 管帽索引修复 | 第 31 轮 | `BENCHMARK §38` |
| 不透明渲染默认（`--alpha-blend` 可选） | 第 32 轮 | `BENCHMARK §39` |
| 着色加边（特征边 section 13 + 独立 LINES pass） | 第 33 轮 | `BENCHMARK §40` |
| MSAA（`--msaa` + 深度子系统隔离） | 第 34 轮 | `BENCHMARK §41` |
| 显示模式（着色 / 线框 / 单色 + HUD 单选） | 第 35 轮 | `BENCHMARK §42` |
| 多选掩码 + 隔离（`--isolate-test` 门禁） | 第 36 轮 | `BENCHMARK §43` |
| 深度-only SSAO（`--ssao` + `--ssao-test` 门禁） | 第 37 轮 | `BENCHMARK §44` |
| 背景色 / 主光控制（`--bg`、`--light-dir`/`--light-intensity`） | 第 38 轮 | `BENCHMARK §45` |
| rebase 合并 + 边/三色/scene node 段（13–17） | 第 39 轮 | `BENCHMARK §47` |
| sustained cost cap（不采用 LOD） | 第 40 轮 | `BENCHMARK §48` |
| per-instance attribute gather | 第 41 轮 | `BENCHMARK §49` |
| 透明两趟绘制（几何远到近） | 第 42 轮 | `BENCHMARK §51` |
| 双路深审修复 + 大模型测试集 | 第 43 轮 | `BENCHMARK §52` |
| 索引去重（顶点吞吐 +34–50%） | 第 44 轮 | `BENCHMARK §57` |
| cost-weighted budget 默认 + tile 粒度研究 | 第 45 轮 | `BENCHMARK §58` |
| 文件级解耦（main/pipeline/converter） | 第 46–48 轮 | `BENCHMARK §59–61` |
| Signal/slot 事件解耦 | 第 49 轮 | `BENCHMARK §62` |
| `fbx_viewer` 更名/UI/操作器/材质 | 第 50–53 轮 | `BENCHMARK §62–67` |
| models 目录扁平化与小件清理 | 第 54 轮 | `BENCHMARK §68` |
| 结构审计后的复用/解耦 | 第 55 轮 | `BENCHMARK §69` |
| 调度小步（continue/p90） | 第 56 轮 | `BENCHMARK §70` |
| 透明几何绘制合并（1 次 MDI） | 第 57 轮 | `BENCHMARK §71` |
| 子 tile 激活（尝试后回退） | 第 58 轮 | `BENCHMARK §72` |
| gather 记录 48→40 B | 第 59 轮 | `BENCHMARK §73` |
| 预算单位统一（成本） | 第 60 轮 | `BENCHMARK §74` |
| 大 tile 数并行排序 | 第 61 轮 | `BENCHMARK §75` |
| 几何名称序列化 | 第 62 轮 | `BENCHMARK §76`（本轮附带） |
| validate 全命令段 + S1 A/B + 64 代理负结果 | 第 63 轮 | `BENCHMARK §76` |

**持久决策（不要重新讨论）**

- **WGL 动态解析 `glCopyBufferSubData`**：OSG 3.6.5 的 `GLExtensions`
  不暴露该入口点；解析失败应静默关闭回流，因为这是排序提示而非正确性
  路径。不要为此升级 OSG 或引入 GL loader。
- **reset 派发规模 = `max(commandCount, tileCount)`，`commandCount = 3*G+2`**：
  命令数组为 `[0..G)` 三角形、`[G..2G)` 边、`[2G]` 代理盒、
  `[2G+1..3G+1)` 救援三角形；漏掉任一尾部
  命令都会让它的 `instanceCount` 永不清零、逐帧累加。新的代理/边命令一律
  经 `UploadedBuffers::proxyCommandIndex()` / `commandCount()` 取址。
- **legacy 激活 SSBO = `max(tileCount, maxTileId + 1)`**：无 tile 表文件
  仍按 `inst.tileId` 索引激活；只按 tileCount 分配会导致逐帧上传
  `GL_INVALID_BUFFER_SIZE`、全场景静默 visible=0。
- **`--validate` 先排空激活再建基线**：否则两次计数之间的新激活会污染
  hide 回归；标准形式 `--validate --benchmark 6 --all-tiles`。
- **世界包围一律用变换后的局部 AABB**（转换器 `expandInstanceAabb`，
  着色器内等价的包围球）：`world = R*(local*scale)+t`，几何局部系可以
  远离实例原点（IFC 资产实测 55 m）；任何 `t ± scale*半对角` 的写法
  都会让近距 tile/实例被误剔（第 28 轮，BENCHMARK §35）。cull 程序的
  binding 5 是 tile 表，几何记录在 binding 7（draw 程序为 5）。
- **frame-hash 是 A/B 门禁**：同相机/同激活集（必须 `--all-tiles`）比
  深度哈希；渐进激活的哈希不可逐位比较；截图只作人工参考。
- **交互永不隐藏几何**：第 8 轮已回退 interactiveCap。Navisworks 的
  “导航时丢弃细节”被解释为**流入预算**语义；渲染级降载只能降精度
  （LOD 代理），不能减少内容。
- **CPU 遮挡器若未来重建，保持近→远提交**：它使用最远面 zMax 保守
  缓冲，顺序敏感；“最大遮挡物优先”适用于最近深度 z-buffer，实测会
  降低命中率。注意：现有实现删除的原因是光栅化过度剔除（丢几何），
  与近→远顺序无关。
- **遮挡掩码只排序、不硬门控**：掩码逐帧突变，硬过滤会饿死转向后的
  新区域（Cesium “stop refinement, not cull”；Guthe 2003 反例）。
- **Hi-Z 只在静止相机使用**：过期金字塔造成的空洞不会自愈（被挖 tile
  不改变深度缓冲）；运动期退化为纯视锥 tile pass。
- **near 平面自适应**：`max(0.05, orbitDistance * 0.01)`；固定 0.1 对
  大场景会把深度压进 `[0.9998, 1]`，Hi-Z 无法分辨。
- **`--no-present` 只测吞吐**：提交会超过 GPU，`active` 瞬间到顶，
  不能用于调度/一致性结论。

## 4. 非目标（明确不采纳）

| Navisworks 机制 | 不采纳原因 |
|---|---|
| 动态 VBO 合并 | 复制顶点、逐实例可编辑性差；MDI + instancing 达到相同 draw call 数 |
| 三角形条带 / 调色板 / TOKENS 编码 | GL 1.x 体积技巧；量化 + mmap 在加载时间上更优 |
| CPU 侧 BVH 剔除 | compute 路径扩展性更好；CPU 核心留给流式/解码 |
| CPU 软件遮挡剔除作为默认路径 | 实测过度剔除会丢几何（`BENCHMARK §20/§22/§28`）；GPU Hi-Z 是唯一默认遮挡路径 |

## 5. 测量协议

- **正确性门禁**：两个合成场景（stress_310k、occlusion_walls_proxy）各跑
  `fvm_viewer <model>.fvm --validate --benchmark 6 --all-tiles`，要求
  `cull-outputs PASS` 与 `hide-instance PASS`（可见数恰好减一）。
- **A/B 几何门禁**：`--frame-hash --benchmark 4 --all-tiles`；同配置连跑
  哈希一致。渐进激活场景的哈希每次可能不同，不能作为门禁。
- **性能协议**：全场景视图 + 近距视图各测；目标 GPU（RTX 2060 SUPER）
  实测优先；RSS 用外部采样器；iGPU 旧数据方差 ±10–15%，只作历史参考。
- **调度协议**：`--motion-test --benchmark 20` + `[sched]` 日志 +
  `tools/analyze_sched_log.py` 断言；不要用 `--no-present`。
- **证据归档**：每次改动在 `BENCHMARK.md` 追加一节，保留测量数字与
  哈希；本文只更新状态与链接。

## 6. 外部调研对照

只列已在实现/决策中实际引用的来源；URL 均为文档中已核验的地址。

| 来源 | 要点 | 本项目处置 |
|---|---|---|
| Cesium for Unreal：<https://cesium.com/blog/2022/08/18/occlusion-culling-cesium-for-unreal/> | 遮挡剔除用于 selection 时坚持 **“stop refinement, not cull”**；遮挡只停止细化/降载，不直接丢弃候选 | **已采纳**（第 26 轮）：tileVisible 回流只做两趟排序，mask==0 的 tile 第二趟仍会激活；回填覆盖全模型 |
| Cesium Native selection：<https://cesium.com/learn/cesium-native/ref-doc/selection-algorithm-details.html> | 遮挡掩码逐帧变化，候选评估需容忍不稳定信号 | **已采纳**为设计约束：mask 是几帧过期的 hint，不是硬谓词 |
| Nanite（Karis，SIGGRAPH 2021）：<https://www.advances.realtimerendering.com/s2021/Karis_Nanite_SIGGRAPH_Advances_2021_final.pdf> | 可见性/遮挡判定在 GPU cull 内，就地生成下帧加载请求；读回必须 fence 化 | **部分采纳**：GPU cull + 8 槽 fence 环非阻塞读回；完整的 GPU 请求生成 **延后**（当前由 CPU 调度器消费 hint） |
| Potree core：<https://github.com/tentone/potree-core> | 点云流式把可见性/遮挡状态作为调度权重，而非硬过滤 | **概念采纳**（排序提示）；点云专用 LOD/分页 **不采纳**（资产是 FBX/BIM） |
| Guthe 2003：<https://feldernkreuz.informatik.uni-bonn.de/backend/v2/files/publications/guthe-2003a-efficient/pdf/guthe_2003_efficient_cf7dbb179c.pdf> | 遮挡集合随视点突变、相邻帧不稳定；硬门控会让转向后的新区域长时间拿不到预算 | **作为反例采纳**：禁止把遮挡 mask 当丢弃条件；这是两趟遍历的直接依据 |
| Funkhouser & Séquin 1993：<https://cs.princeton.edu/~funk/sig93.pdf> | 复杂场景的优先级/帧预算自适应显示（经典来源） | **概念采纳**：P=f(D,A,V) + 每帧预算遍历；具体算法 **未照搬** |
| Navisworks Graphics Pipeline：<https://www.thecandidstartup.org/2023/03/27/navisworks-graphics-pipeline.html> | Flatten、优先级 BVH、软件遮挡、帧率保障 | **采纳语义**（扁平化/优先级/预算/遮挡）；软件遮挡与动态 VBO 合并 **不采纳**（§4） |
| Navisworks File Formats：<https://www.thecandidstartup.org/2023/10/30/navisworks-file-formats.html> | 容器/分块/属性分页的组织方式 | **参考**：影响属性随 tile 序布局与 out-of-core 规划；未照搬格式 |
| Navisworks vs Nanite：<https://www.thecandidstartup.org/2023/04/03/nanite-graphics-pipeline.html> | CPU 时代管线与现代 GPU-driven 的差异 | **参考**：确认本项目的 GPU 剔除/MDI 路线，而非复刻 VBO 合并 |

落地映射：V 项遮挡回流是“排序提示 + 两趟预算”的具体实现；导航期
V 项由 `setViewProjection` 的视锥优先级 0 覆盖，静止期才携带真实遮挡
信息用于回填排序。硬门控反例与相关来源的详细论证见
`BENCHMARK §33` 与本节上表。
