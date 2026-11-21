#ifndef PS2_RUNTIME_IMPL_H
#define PS2_RUNTIME_IMPL_H

// 运行时内部使用的完整类型集合（GS / VU1 / 音频 / 手柄 / ROM / VFS）。
// ps2_runtime.h 只保留前置声明与指针成员，重编译产物不需要包含本头；
// 任何真正调用 runtime.gs()/memory() 等接口的 cpp 才包含它。
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/ps2_memory.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_vu1.h"
#include "runtime/ps2_audio.h"
#include "runtime/ps2_pad.h"
#include "runtime/ps2_rom_device.h"
#include "runtime/ps2_vfs.h"
#include "ps2_runtime.h"

#endif // PS2_RUNTIME_IMPL_H
