# PS2 硬件资料

- **内容**：GS 专题 HTML、PS2tek 页面/内存与 IO 映射，以及 PCSX2 的 VU/VIF 源码摘录。
- **官方手册 PDF（不入库）**：EE / GS / VU 官方手册因版权原因不随仓库分发（`.gitignore` 已忽略 `docs/ps2-hw/*.pdf`）。需要时按 `SOURCES.txt` §A 的链接自行下载到本目录，文件名保持与 `SOURCES.txt` 一致。
- **PCSX2 摘录**：`pcsx2-2.8.2/` 是 tag `v2.8.2` 的 13 个 VU/VIF 相关文件（GPLv3，许可证见目录内 `COPYING.GPLv3`），仅作参考、不参与构建；逐文件说明见 `SOURCES.txt` §D。全量源码不在本目录。
- **来源**：均为公开可下载资料，收集日期与逐文件出处见 `SOURCES.txt`。
- **状态**：只读参考，不要修改 HTML；需要补充时新增文件并在 `SOURCES.txt` 记录来源。
- **用法**：查寄存器/图元行为先 `Grep` HTML；需要完整章节时查本地 PDF（自行下载）。
