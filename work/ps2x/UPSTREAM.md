# 上游工具：PS2Recomp

- 仓库：https://github.com/ran-j/PS2Recomp （GPLv3）
- 本地位置：`work/ps2x/`（唯一一份，不要在别处再放副本）
- 引入方式：源码快照（非 submodule），基线提交 `f891b34`，快照日期 2026-11-15
- 重编译器：`work/ps2x-build/ps2xRecomp/ps2_recomp`（由本目录源码构建）
- 构建源目录可用 `grep CMAKE_HOME_DIRECTORY work/ps2x-build/CMakeCache.txt` 核对

## 规则

1. 升级只通过 `bash tools/sync_upstream.sh` 查看差异，人工决定，禁止自动合并。
2. 本地对上游的修改必须记在下表；重新生成后若上游已修同一问题，删除本地补丁。
3. 重编译器/分析器的修复属于“层 1 转译”，不要写进 runtime。

## 本地补丁记录

| 文件 | 原因 | 状态 |
|---|---|---|
| `ps2xRecomp/src/lib/function_emitter.cpp` | 延迟槽指令漏译修复 | 未验证（尚未与上游 diff 对照） |
| `ps2xRecomp/src/lib/ps2_recompiler.cpp` | 入口/数据区处理修复 | 未验证（尚未与上游 diff 对照） |
| `ps2xRuntime/src/lib/Kernel/Stubs/MPEG.cpp` | HLE 行为改动（PCM_DRAIN、ring patch / audio-from-ring 等）+ 调试探针（全部由 `PS2X_*` 环境变量门控，默认关）；`PS2X_MOVIE_TIME_MODE_FORCE` 临时补丁已删 | 行为改动未逐条对照上游；探针为调试用 |

核对前按“本地补丁仍然存在”处理；确认上游已修后再删除本地补丁。

## 已知上游线索

- 提交 `f4309cd`（2026-08-11）：EE scheduler 重构，含 `bad wip mpeg fix`、`cheap copy from host`。
- PR #412：GetPicture 无帧时调用 libmpeg NoData 回调。
- PR #414：无 CD 数据流时结束 `sceMpegIsEnd`。
- PR #376：`sceMpegCreate` 清 end-of-stream word。
