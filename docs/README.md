# 文档索引

本目录文档的唯一职责：让后续代理在读代码前先建立正确的现行实现认知。
事实以代码为准；出现冲突时以 `ARCHITECTURE.md` 与源码为准。

建议阅读顺序（5 份文档 + AGENTS 摘要）：

1. **ARCHITECTURE.md** —— 现行实现单一事实源（FVM 格式、缓冲、着色器、帧循环、调度、预算、内存、验证），含 mermaid 图。
2. **PARITY_ROADMAP.md** —— 现状与差距：Navisworks 对照、P0/P1/P2 差距、已落地索引、非目标、测量协议、外部调研。
3. **BENCHMARK_STANDARD.md** —— 基准口径/阈值/工具（先看这个）；
4. **BENCHMARK.md** —— 按轮次追加的实测证据档案；正文是历史测量，不改写。
4. **NAVISWORKS_PIPELINE.md** —— 外部资料：Navisworks 渲染管线研究。
5. **NAVISWORKS_RESEARCH.md** —— 外部资料：Navisworks 格式与数据模型研究。
6. **../AGENTS.md** —— 代理协作约定与环境摘要（构建、门禁、git 规则）。

交叉引用约定：实现细节只写在 `ARCHITECTURE.md`；差距与优先级只写在
`PARITY_ROADMAP.md`；测量数字只放在 `BENCHMARK.md`；其余文件链接过去。
