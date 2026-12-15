// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include "common/archives.h"
#include "common/hacks/hack_manager.h"
#include "common/microprofile.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/framebuffer_layout.h"
#include <algorithm>
#include <array>
#include <fmt/ranges.h>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/hle/service/gsp/gsp_gpu.h"
#include "core/memory.h"
#include "core/perf_stats.h"
#include "core/hle/service/plgldr/plgldr.h"
#include "core/loader/loader.h"
#include "video_core/debug_utils/debug_utils.h"
#include "video_core/gpu.h"
#include "video_core/gpu_debugger.h"
#include "video_core/gpu_impl.h"
#include "video_core/pica/pica_core.h"
#include "video_core/pica/regs_lcd.h"
#include "video_core/renderer_base.h"
#ifdef ENABLE_VULKAN
#include "video_core/renderer_vulkan/renderer_vulkan.h"
#endif
#include "video_core/renderer_software/sw_blitter.h"
#include "video_core/right_eye_disabler.h"
#include "video_core/video_core.h"

namespace VideoCore {

constexpr VAddr VADDR_LCD = 0x1ED02000;
constexpr VAddr VADDR_GPU = 0x1EF00000;

class DelayGenerator {
private:
    DelayGenerator() = default;

    // Average transfer speed based on measurements taken from real
    // hardware. 4 different modes have been taken into consideration:
    // RAM -> RAM, RAM -> VRAM, VRAM -> RAM and VRAM -> VRAM.
    // Furthermore, measurements are split into DMA transfers and tex
    // copies. For simplicity, we will assume fills are as fast as
    // texture copies.

    static constexpr double mibps_to_ns_per_byte(double mib_per_sec) {
        return 1'000'000'000.0 / (mib_per_sec * 1024.0 * 1024.0);
    }

    static constexpr std::array<std::array<double, 4>, 2> speed_mibps = {
        {{
             190.0, // DMA RAMTORAM
             310.0, // DMA RAMTOVRAM
             380.0, // DMA VRAMTORAM
             380.0, // DMA VRAMTOVRAM
         },
         {
             450.0,  // TEX RAMTORAM
             3100.0, // TEX RAMTOVRAM
             5400.0, // TEX VRAMTORAM
             5400.0, // TEX VRAMTOVRAM
         }}};

public:
    enum class CopyMode {
        RAMTORAM,
        RAMTOVRAM,
        VRAMTORAM,
        VRAMTOVRAM,
    };

    static CopyMode GetCopyMode(bool input_vram, bool output_vram) {
        if (!input_vram && !output_vram) {
            return CopyMode::RAMTORAM;
        } else if (!input_vram && output_vram) {
            return CopyMode::RAMTOVRAM;
        } else if (input_vram && !output_vram) {
            return CopyMode::VRAMTORAM;
        } else {
            return CopyMode::VRAMTOVRAM;
        }
    }

    static u64 CalculateDelayNanoseconds(CopyMode mode, bool is_textre, size_t size) {
        double base_ns_per_byte =
            mibps_to_ns_per_byte(speed_mibps[is_textre][static_cast<u32>(mode)]);

        return static_cast<u64>(size * base_ns_per_byte);
    }
};

MICROPROFILE_DEFINE(GPU_DisplayTransfer, "GPU", "DisplayTransfer", MP_RGB(100, 100, 255));
MICROPROFILE_DEFINE(GPU_CmdlistProcessing, "GPU", "Cmdlist Processing", MP_RGB(100, 255, 100));

GPU::GPU(Core::System& system, Frontend::EmuWindow& emu_window,
         Frontend::EmuWindow* secondary_window)
    : right_eye_disabler{std::make_unique<RightEyeDisabler>(*this)},
      impl{std::make_unique<Impl>(system, emu_window, secondary_window)} {
    RegisterVBlank();

    // Bind the rasterizer to the PICA GPU
    impl->pica.BindRasterizer(impl->rasterizer);
}

void GPU::RegisterVBlank() {
    impl->vblank_event = impl->timing.RegisterEvent(
        "GPU::VBlankCallback",
        [this](uintptr_t user_data, s64 cycles_late) { VBlankCallback(user_data, cycles_late); });
    impl->timing.ScheduleEvent(FRAME_TICKS, impl->vblank_event);
}

bool GPU::SupportsRewindPreparation() const {
#ifdef ENABLE_VULKAN
    return dynamic_cast<Vulkan::RendererVulkan*>(impl->renderer.get()) != nullptr;
#else
    return false;
#endif
}

bool GPU::PrepareForRewind(std::function<void()>& restore) {
#ifdef ENABLE_VULKAN
    if (auto* renderer = dynamic_cast<Vulkan::RendererVulkan*>(impl->renderer.get())) {
        // The backend rechecks retained guest textures after VRAM and FCRAM
        // are restored. Future render targets are discarded.
        renderer->PrepareForRewind(restore);
        // Both handlers owned the old GSP. Release them before services go away.
        SetInterruptHandler({});
        Core::PerfStats::vblank_rate_multiplier.store(1);
        return true;
    }
#endif
    return false;
}

GPU::~GPU() {
    // Local change (OoT3D 120 Hz mode): never carry the doubled rate over to another title.
    Core::PerfStats::vblank_rate_multiplier.store(1);
}

constexpr Result ResultInvalidGpuBuffer(ErrorDescription::InvalidAddress, ErrorModule::GX,
                                        ErrorSummary::InvalidArgument,
                                        ErrorLevel::Usage); // 0xE0E02BF5
constexpr Result ResultUnknownGxCommand(ErrorDescription::NotImplemented, ErrorModule::GX,
                                        ErrorSummary::NotSupported,
                                        ErrorLevel::Usage); // 0xE0C02BF4

std::optional<PAddr> GPU::VirtualToPhysicalAddress(VAddr addr, u32 size) {
    // Address translation of the GSP module.
    // The linear heaps and the New 3DS extra memory must contain both the start,
    // and the end of the buffer, VRAM only the start. The ends of the
    // ranges are inclusive.
    const VAddr end = addr + size;
    const auto contains = [addr, end](VAddr range_start, VAddr range_end) {
        return addr >= range_start && addr <= range_end && end >= range_start && end <= range_end;
    };

    if (contains(Memory::LINEAR_HEAP_VADDR, Memory::LINEAR_HEAP_VADDR_END)) {
        return addr - Memory::LINEAR_HEAP_VADDR + Memory::FCRAM_PADDR;
    }
    if (contains(Memory::NEW_LINEAR_HEAP_VADDR, Memory::NEW_LINEAR_HEAP_VADDR_END)) {
        return addr - Memory::NEW_LINEAR_HEAP_VADDR + Memory::FCRAM_PADDR;
    }
    if (addr >= Memory::VRAM_VADDR && addr <= Memory::VRAM_VADDR_END) {
        return addr - Memory::VRAM_VADDR + Memory::VRAM_PADDR;
    }
    if (contains(Memory::N3DS_EXTRA_RAM_VADDR, Memory::N3DS_EXTRA_RAM_VADDR_END)) {
        return addr - Memory::N3DS_EXTRA_RAM_VADDR + Memory::N3DS_EXTRA_RAM_PADDR;
    }

    // TODO(PabloMK7): Find a better way to handle this.
    PAddr plg_fb_addr;
    if (contains(Memory::PLUGIN_3GX_FB_VADDR, Memory::PLUGIN_3GX_FB_VADDR_END) &&
        (plg_fb_addr = impl->system.Memory().Plugin3GXFramebufferAddress())) {
        return addr - Memory::PLUGIN_3GX_FB_VADDR + plg_fb_addr;
    }

    LOG_ERROR(HW_GPU, "Invalid GPU buffer address 0x{:08X} (size 0x{:X})", addr, size);
    return std::nullopt;
}

void GPU::SetInterruptHandler(Service::GSP::InterruptHandler handler) {
    impl->signal_interrupt = handler;
    impl->pica.SetInterruptHandler(handler);
}

void GPU::FlushRegion(PAddr addr, u32 size) {
    impl->rasterizer->FlushRegion(addr, size);
}

void GPU::InvalidateRegion(PAddr addr, u32 size) {
    impl->rasterizer->InvalidateRegion(addr, size);
}

void GPU::ClearAll(bool flush) {
    impl->rasterizer->ClearAll(flush);
}

Result GPU::Execute(const Service::GSP::Command& command) {
    using Service::GSP::CommandId;
    auto& regs = impl->pica.regs;
    Result result = ResultSuccess;

    switch (command.id) {
    case CommandId::RequestDma: {
        impl->system.Memory().RasterizerFlushVirtualRegion(
            command.dma_request.source_address, command.dma_request.size, Memory::FlushMode::Flush);
        impl->system.Memory().RasterizerFlushVirtualRegion(command.dma_request.dest_address,
                                                           command.dma_request.size,
                                                           Memory::FlushMode::Invalidate);

        // TODO(Subv): These memory accesses should not go through the application's memory mapping.
        // They should go through the GSP module's memory mapping.
        const auto process = impl->system.Kernel().GetCurrentProcess();
        impl->memory.CopyBlock(*process, command.dma_request.dest_address,
                               command.dma_request.source_address, command.dma_request.size);

        auto is_vram = [&](u32 addr) {
            return addr >= Memory::VRAM_VADDR && addr <= Memory::VRAM_VADDR_END;
        };

        u64 delay = DelayGenerator::CalculateDelayNanoseconds(
            DelayGenerator::GetCopyMode(is_vram(command.dma_request.source_address),
                                        is_vram(command.dma_request.dest_address)),
            false, command.dma_request.size);

        impl->signal_interrupt(Service::GSP::InterruptId::DMA, delay);
        break;
    }
    case CommandId::SubmitCmdList: {
        auto& params = command.submit_gpu_cmdlist;
        auto& cmdbuffer = regs.internal.pipeline.command_buffer;

        // Write to the command buffer GPU registers.
        // The GSP module uses address 0 when the buffer is not in GPU visible memory.
        const PAddr address = VirtualToPhysicalAddress(params.address, params.size).value_or(0);
        cmdbuffer.addr[0].Assign(address >> 3);
        cmdbuffer.size[0].Assign(params.size >> 3);
        cmdbuffer.trigger[0] = 1;

        // Trigger processing of the command list
        SubmitCmdList(0);
        break;
    }
    case CommandId::MemoryFill: {
        auto& params = command.memory_fill;
        auto& memfill = regs.memory_fill_config;

        const auto translate = [this](u32 start, u32 end) -> std::optional<PAddr> {
            if (start >= end) {
                return std::nullopt;
            }
            return VirtualToPhysicalAddress(start, end - start);
        };

        // Write to the memory fill GPU registers.
        // If both buffers are set GSP dispatches PSC0 only.
        const bool has_both_bufs = params.start1 != 0 && params.start2 != 0;
        if (params.start1 != 0) {
            const auto start = translate(params.start1, params.end1);
            if (!start) {
                result = ResultInvalidGpuBuffer;
                break;
            }
            memfill[0].address_start = *start >> 3;
            memfill[0].address_end = (*start + params.end1 - params.start1) >> 3;
            memfill[0].value_32bit = params.value1;
            memfill[0].control = params.control1;
            MemoryFill(0, has_both_bufs ? std::numeric_limits<u32>::max() : 0);
        }
        if (params.start2 != 0) {
            const auto start = translate(params.start2, params.end2);
            if (!start) {
                result = ResultInvalidGpuBuffer;
                break;
            }
            memfill[1].address_start = *start >> 3;
            memfill[1].address_end = (*start + params.end2 - params.start2) >> 3;
            memfill[1].value_32bit = params.value2;
            memfill[1].control = params.control2;
            MemoryFill(1, has_both_bufs ? 0 : 1);
        }
        break;
    }
    case CommandId::DisplayTransfer: {
        auto& params = command.display_transfer;
        auto& display_transfer = regs.display_transfer_config;

        // Write to the transfer engine GPU registers.
        // The GSP module uses address 0 when the buffer is not in GPU visible memory (only the
        // first byte is checked).
        display_transfer.input_address =
            VirtualToPhysicalAddress(params.in_buffer_address, 1).value_or(0) >> 3;
        display_transfer.output_address =
            VirtualToPhysicalAddress(params.out_buffer_address, 1).value_or(0) >> 3;
        display_transfer.input_size = params.in_buffer_size;
        display_transfer.output_size = params.out_buffer_size;
        display_transfer.flags = params.flags;
        display_transfer.trigger.Assign(1);

        // Trigger the display transfer.
        MemoryTransfer();
        break;
    }
    case CommandId::TextureCopy: {
        auto& params = command.texture_copy;
        auto& texture_copy = regs.display_transfer_config;

        // Write to the transfer engine GPU registers.
        // The GSP module uses address 0 when the buffer is not in GPU visible memory.
        texture_copy.input_address =
            VirtualToPhysicalAddress(params.in_buffer_address, params.size).value_or(0) >> 3;
        texture_copy.output_address =
            VirtualToPhysicalAddress(params.out_buffer_address, params.size).value_or(0) >> 3;
        texture_copy.texture_copy.size = params.size;
        texture_copy.texture_copy.input_size = params.in_width_gap;
        texture_copy.texture_copy.output_size = params.out_width_gap;
        texture_copy.flags = params.flags;
        texture_copy.trigger.Assign(1);

        // Trigger the texture copy.
        MemoryTransfer();
        break;
    }
    case CommandId::CacheFlush: {
        // Rasterizer flushing handled elsewhere in CPU read/write and other GPU handlers
        // Use command.cache_flush.regions to implement this handler
        break;
    }
    default:
        LOG_ERROR(HW_GPU, "Unknown command {:#08X}", command.id.Value());
        result = ResultUnknownGxCommand;
    }

    // Notify debugger that a GSP command was processed.
    if (impl->debug_context) {
        impl->debug_context->OnEvent(Pica::DebugContext::Event::GSPCommandProcessed, &command);
    }
    return result;
}

void GPU::SetBufferSwap(u32 screen_id, const Service::GSP::FrameBufferInfo& info) {
    auto& framebuffer = impl->pica.regs.framebuffer_config[screen_id];
    const u32 mode = info.format & 0x70;

    // With neither the 2D (0x40) nor the 3D (0x20) bit set the screen shows
    // 800 lines of the left framebuffer instead of 400.
    if (screen_id == 0) {
        if (mode == 0x00) {
            framebuffer.height.Assign(800);
        } else if (mode == 0x20 || mode == 0x40) {
            framebuffer.height.Assign(400);
        }
    }

    // The GSP module does not apply a framebuffer outside GPU visible memory. The right address
    // is used only for the top screen in stereoscopic mode and when it is not zero.
    // Otherwise the left address is used for both eyes.
    const auto phys_address_left = VirtualToPhysicalAddress(info.address_left, info.stride);
    if (!phys_address_left) {
        return;
    }

    // Update framebuffer properties.
    if (screen_id == 0) {
        const bool stereoscopic = mode == 0x20;
        const PAddr phys_address_right =
            (!stereoscopic || info.address_right == 0)
                ? *phys_address_left
                : VirtualToPhysicalAddress(info.address_right, info.stride).value_or(0);
        if (info.active_fb == 0) {
            framebuffer.address_right1 = phys_address_right;
        } else {
            framebuffer.address_right2 = phys_address_right;
        }
        right_eye_disabler->OnTopScreenSwap(*phys_address_left, phys_address_right);
    }
    if (info.active_fb == 0) {
        framebuffer.address_left1 = *phys_address_left;
    } else {
        framebuffer.address_left2 = *phys_address_left;
    }

    framebuffer.stride = info.stride;
    framebuffer.format = (framebuffer.format & 0xFFFF0000) | (info.format & 0xFFFF);
    framebuffer.active_fb = info.shown_fb & 0xFF;

    // Notify debugger about the buffer swap.
    if (impl->debug_context) {
        impl->debug_context->OnEvent(Pica::DebugContext::Event::BufferSwapped, nullptr);
    }

    if (screen_id == 0) {
        MicroProfileFlip();
        impl->system.perf_stats->EndGameFrame();
    }
}

void GPU::SetColorFill(const Pica::ColorFill& fill) {
    impl->pica.regs_lcd.color_fill_top = fill;
    impl->pica.regs_lcd.color_fill_bottom = fill;
}

// Local change (2026-12-11): an access to an unknown GPU address used to be UNREACHABLE (kills
// Azahar). Log it with the guest registers of the running core and carry on (reads return 0).
// With the JIT the PC is the start of the current block and other registers may be stale; for
// exact values run with the interpreter (use_cpu_jit = false).
static void LogUnknownGpuAccess(Core::System& system, const char* what, VAddr addr, u32 data) {
    static u32 count = 0;
    ++count;
    if (count > 32 && (count % 4096) != 0) {
        return;
    }
    u32 pc = 0, lr = 0, sp = 0;
    std::array<u32, 13> r{};
    if (system.IsPoweredOn()) {
        auto& core = system.GetRunningCore();
        pc = core.GetPC();
        lr = core.GetReg(14);
        sp = core.GetReg(13);
        for (int i = 0; i < 13; i++) {
            r[i] = core.GetReg(i);
        }
    }
    LOG_CRITICAL(HW_GPU,
                 "{} unknown GPU address {:#010X} (data {:#010X}) PC={:#010X} LR={:#010X} "
                 "SP={:#010X} r0-r12={:08X} (#{}, ignored)",
                 what, addr, data, pc, lr, sp, fmt::join(r, " "), count);
}

u32 GPU::ReadReg(VAddr addr) {
    switch (addr & 0xFFFFF000) {
    case VADDR_LCD: {
        const u32 offset = addr - VADDR_LCD;
        const u32 index = offset / sizeof(u32);
        ASSERT(addr % sizeof(u32) == 0);
        ASSERT(index < Pica::RegsLcd::NumIds());
        return impl->pica.regs_lcd[index];
    }
    case VADDR_GPU:
    case VADDR_GPU + 0x1000: {
        const u32 offset = addr - VADDR_GPU;
        const u32 index = offset / sizeof(u32);
        ASSERT(addr % sizeof(u32) == 0);
        ASSERT(index < Pica::PicaCore::Regs::NUM_REGS);
        return impl->pica.regs.reg_array[index];
    }
    default:
        LogUnknownGpuAccess(impl->system, "Read from", addr, 0);
        return 0;
    }
}

void GPU::WriteReg(VAddr addr, u32 data) {
    switch (addr & 0xFFFFF000) {
    case VADDR_LCD: {
        const u32 offset = addr - VADDR_LCD;
        const u32 index = offset / sizeof(u32);
        ASSERT(addr % sizeof(u32) == 0);
        ASSERT(index < Pica::RegsLcd::NumIds());
        impl->pica.regs_lcd[index] = data;
        break;
    }
    case VADDR_GPU:
    case VADDR_GPU + 0x1000: {
        const u32 offset = addr - VADDR_GPU;
        const u32 index = offset / sizeof(u32);

        ASSERT(addr % sizeof(u32) == 0);
        ASSERT(index < Pica::PicaCore::Regs::NUM_REGS);
        impl->pica.regs.reg_array[index] = data;

        // Handle registers that trigger GPU actions
        switch (index) {
        case GPU_REG_INDEX(memory_fill_config[0].trigger):
            MemoryFill(0, 0);
            break;
        case GPU_REG_INDEX(memory_fill_config[1].trigger):
            MemoryFill(1, 1);
            break;
        case GPU_REG_INDEX(display_transfer_config.trigger):
            MemoryTransfer();
            break;
        case GPU_REG_INDEX(internal.pipeline.command_buffer.trigger[0]):
            SubmitCmdList(0);
            break;
        case GPU_REG_INDEX(internal.pipeline.command_buffer.trigger[1]):
            SubmitCmdList(1);
            break;
        default:
            break;
        }
        break;
    }
    default:
        LogUnknownGpuAccess(impl->system, "Write to", addr, data);
        break;
    }
}

VideoCore::RendererBase& GPU::Renderer() {
    return *impl->renderer;
}

Pica::PicaCore& GPU::PicaCore() {
    return impl->pica;
}

const Pica::PicaCore& GPU::PicaCore() const {
    return impl->pica;
}

GraphicsDebugger& GPU::Debugger() {
    return impl->gpu_debugger;
}

#ifdef ENABLE_FREECAM
void GPU::SetFreeCam(const std::array<f32, 16>& matrix, bool skip_2d) {
    impl->rasterizer->SetFreeCam(matrix, skip_2d);
}
#endif

void GPU::ApplyPerProgramSettings(u64 program_ID) {
    auto hack = Common::Hacks::hack_manager.GetHack(
        Common::Hacks::HackType::ACCURATE_MULTIPLICATION, program_ID);
    bool use_accurate_mul = Settings::values.shaders_accurate_mul.GetValue();
    if (hack) {
        switch (hack->mode) {
        case Common::Hacks::HackAllowMode::DISALLOW:
            use_accurate_mul = false;
            break;
        case Common::Hacks::HackAllowMode::FORCE:
            use_accurate_mul = true;
            break;
        case Common::Hacks::HackAllowMode::ALLOW:
        default:
            break;
        }
    }
    impl->rasterizer->SetAccurateMul(use_accurate_mul);

    const bool accurate_color_truncation =
        Common::Hacks::hack_manager.GetHackAllowMode(
            Common::Hacks::HackType::ACCURATE_COLOR_TRUNCATION, program_ID,
            Common::Hacks::HackAllowMode::DISALLOW) == Common::Hacks::HackAllowMode::FORCE;
    impl->rasterizer->SetAccurateColorTruncation(accurate_color_truncation);
}

void GPU::SubmitCmdList(u32 index) {
    // Check if a command list was triggered.
    auto& config = impl->pica.regs.internal.pipeline.command_buffer;
    if (!config.trigger[index]) {
        return;
    }

    MICROPROFILE_SCOPE(GPU_CmdlistProcessing);

    // Forward command list processing to the PICA core.
    const PAddr addr = config.GetPhysicalAddress(index);
    const u32 size = config.GetSize(index);

    // Do not process the list if the memory range is not sane.
    auto& memory = impl->system.Memory();
    const u8* head = memory.GetPhysicalPointer(addr);
    if (!head || (size != 0 && memory.GetPhysicalPointer(addr + size - 1) != head + size - 1)) {
        LOG_ERROR(HW_GPU, "Invalid command list address 0x{:08X} (size 0x{:X})", addr, size);
        impl->signal_interrupt(Service::GSP::InterruptId::P3D, 0);
        config.trigger[index] = 0;
        return;
    }

    impl->pica.ProcessCmdList(addr, size);
    config.trigger[index] = 0;
}

void GPU::MemoryFill(u32 index, u32 intr_index) {
    // Check if a memory fill was triggered.
    auto& config = impl->pica.regs.memory_fill_config[index];
    if (!config.trigger) {
        return;
    }

    // Perform memory fill.
    if (right_eye_disabler->ShouldAllowFill(config.GetStartAddress(), config.GetEndAddress()) &&
        !impl->rasterizer->AccelerateFill(config)) {
        impl->sw_blitter->MemoryFill(config);
    }

    // Treat fill as texture transfer from VRAM
    u64 delay = DelayGenerator::CalculateDelayNanoseconds(
        DelayGenerator::GetCopyMode(true, config.IsVRAM()), true,
        config.GetEndAddress() - config.GetStartAddress());

    // It seems that it won't signal interrupt if "address_start" is zero.
    // TODO: hwtest this
    if (config.GetStartAddress() != 0) {
        if (intr_index == 0) {
            impl->signal_interrupt(Service::GSP::InterruptId::PSC0, delay);
        } else if (intr_index == 1) {
            impl->signal_interrupt(Service::GSP::InterruptId::PSC1, delay);
        }
    }

    // Reset "trigger" flag and set the "finish" flag
    // This was confirmed to happen on hardware even if "address_start" is zero.
    config.trigger.Assign(0);
    config.finished.Assign(1);
}

void GPU::MemoryTransfer() {
    // Check if a transfer was triggered.
    auto& config = impl->pica.regs.display_transfer_config;
    if (!config.trigger.Value()) {
        return;
    }

    MICROPROFILE_SCOPE(GPU_DisplayTransfer);

    // Notify debugger about the display transfer.
    if (impl->debug_context) {
        impl->debug_context->OnEvent(Pica::DebugContext::Event::IncomingDisplayTransfer, nullptr);
    }

    u64 delay{};
    // Perform memory transfer
    if (config.is_texture_copy) {
        right_eye_disabler->OnTextureCopy(config.GetPhysicalInputAddress());
        if (!impl->rasterizer->AccelerateTextureCopy(config)) {
            impl->sw_blitter->TextureCopy(config);
        }
        delay = DelayGenerator::CalculateDelayNanoseconds(
            DelayGenerator::GetCopyMode(config.IsInputVRAM(), config.IsOutputVRAM()), true,
            config.texture_copy.size);
    } else {
        right_eye_disabler->OnDisplayTransfer(config);
        if (!impl->rasterizer->AccelerateDisplayTransfer(config)) {
            impl->sw_blitter->DisplayTransfer(config);
        }
        delay = DelayGenerator::CalculateDelayNanoseconds(
            DelayGenerator::GetCopyMode(config.IsInputVRAM(), config.IsOutputVRAM()), true,
            config.input_width * config.input_height * BytesPerPixel(config.input_format));
    }

    // Complete transfer.
    config.trigger.Assign(0);
    impl->signal_interrupt(Service::GSP::InterruptId::PPF, delay);
}

// ---------------------------------------------------------------------------------------------
// Local change (OoT3D native-FPS mod, 2026-11-26): real 120 Hz VBlank mode.
// VBlank fires every FRAME_TICKS / 2 only while ALL of these hold; otherwise stock behaviour:
//   1. a process with title ID 0004000000033500 (OoT3D USA) exists,
//   2. the options mod is loaded ("data:/modopts.dat" at 0x6113A4),
//   3. the mod's switch byte at 0x61243B (settings 0x612404 + 0x37) is 4,
//   4. the game code asks for it: u32 'F120' at 0x630FF8 (act60 run-time state page).
// While active, Azahar writes u32 'A120' to 0x630FFC on every VBlank, so the game can tell that
// this emulator really delivers 120 VBlanks per second. It writes 0 there once when it leaves.
// Nothing is interpolated or generated: each VBlank presents what the game rendered.
namespace {
constexpr u64 OOT3D_USA_TITLE_ID = 0x0004000000033500ULL;
constexpr VAddr OOT3D_MOD_SIG_ADDR = 0x006113A4;
constexpr char OOT3D_MOD_SIG[] = "data:/modopts.dat";
constexpr VAddr OOT3D_SWITCH_ADDR = 0x0061243B;
constexpr u8 OOT3D_SWITCH_120 = 4;
constexpr VAddr OOT3D_REQ_ADDR = 0x00630FF8;
constexpr u32 OOT3D_REQ_MAGIC = 0x30323146; // "F120"
constexpr VAddr OOT3D_ACK_ADDR = 0x00630FFC;
constexpr u32 OOT3D_ACK_MAGIC = 0x30323141; // "A120"
constexpr u32 OOT3D_120HZ_CPU_PERCENT = 220; // emulated CPU clock while the 120 Hz mode is active

bool UpdateOoT3D120HzMode(Core::System& system, Memory::MemorySystem& memory, bool was_active) {
    const Kernel::Process* app = nullptr;
    for (const auto& process : system.Kernel().GetProcessList()) {
        if (process && process->codeset && process->codeset->program_id == OOT3D_USA_TITLE_ID) {
            app = process.get();
            break;
        }
    }
    if (!app) {
        return false;
    }

    bool active = false;
    if (memory.IsValidVirtualAddress(*app, OOT3D_SWITCH_ADDR) &&
        memory.IsValidVirtualAddress(*app, OOT3D_ACK_ADDR + 3) &&
        memory.IsValidVirtualAddress(*app, OOT3D_MOD_SIG_ADDR + sizeof(OOT3D_MOD_SIG) - 1)) {
        u8 switch_byte = 0;
        u32 request = 0;
        char sig[sizeof(OOT3D_MOD_SIG)]{};
        memory.ReadBlock(*app, OOT3D_SWITCH_ADDR, &switch_byte, sizeof(switch_byte));
        memory.ReadBlock(*app, OOT3D_REQ_ADDR, &request, sizeof(request));
        memory.ReadBlock(*app, OOT3D_MOD_SIG_ADDR, sig, sizeof(sig));
        active = switch_byte == OOT3D_SWITCH_120 && request == OOT3D_REQ_MAGIC &&
                 std::memcmp(sig, OOT3D_MOD_SIG, sizeof(sig)) == 0;

        if (active) {
            memory.WriteBlock(*app, OOT3D_ACK_ADDR, &OOT3D_ACK_MAGIC, sizeof(OOT3D_ACK_MAGIC));
        } else if (was_active) {
            const u32 zero = 0;
            memory.WriteBlock(*app, OOT3D_ACK_ADDR, &zero, sizeof(zero));
        }
    }
    return active;
}

// ---------------------------------------------------------------------------------------------
// Local change (2026-11-26): built-in version of the "OoT3D-AspectAuto" helper.
// The OoT3D options mod has an "Aspect Ratio" setting (a width/height pair in the game's memory)
// but a 3DS game cannot see the host window. On every VBlank this looks at the shape the top
// screen is drawn at and keeps the mod's pair on the closest preset. Because it runs every
// VBlank, the setting also comes back at once after a save state is loaded.
// Only acts when an OoT3D process (JPN/USA/EUR) with the mod's signature string is running.
struct OoT3DAspectLayout {
    u64 title_id;
    VAddr sig_addr;
    VAddr var_addr;
};
constexpr OoT3DAspectLayout OOT3D_ASPECT_LAYOUTS[] = {
    {0x0004000000033500ULL, 0x006113A4, 0x006125B8}, // USA
    {0x0004000000033600ULL, 0x006113A4, 0x006125B8}, // EUR
    {0x0004000000033400ULL, 0x006113A0, 0x006125B4}, // JPN
};
struct OoT3DAspectPreset {
    double ratio;
    u16 w;
    u16 h;
    const char* name;
};
constexpr OoT3DAspectPreset OOT3D_ASPECT_PRESETS[] = {
    {4.0 / 3.0, 1440, 1080, "4:3"},       {3.0 / 2.0, 2160, 1440, "3:2"},
    {16.0 / 10.0, 1920, 1200, "16:10"},   {5.0 / 3.0, 400, 240, "5:3"},
    {16.0 / 9.0, 1920, 1080, "16:9"},     {18.0 / 9.0, 2160, 1080, "18:9"},
    {19.5 / 9.0, 2340, 1080, "19.5:9"},   {2560.0 / 1080.0, 2560, 1080, "21:9"},
    {32.0 / 9.0, 3840, 1080, "32:9"},
};

void UpdateOoT3DAspect(Core::System& system, Memory::MemorySystem& memory,
                       const Layout::FramebufferLayout& layout) {
    // Local change (2026-12-05): switchable (Graphics > Enhancements, also per game). When off,
    // the pair is left as the game / the mod's own menu set it.
    if (!Settings::values.oot3d_aspect_auto.GetValue()) {
        return;
    }
    // Shape of the area the top screen is stretched to (the whole window if that is unknown).
    u32 w = layout.width;
    u32 h = layout.height;
    if (layout.top_screen_enabled && layout.is_rotated && layout.top_screen.GetWidth() >= 160 &&
        layout.top_screen.GetHeight() >= 96) {
        w = layout.top_screen.GetWidth();
        h = layout.top_screen.GetHeight();
    }
    if (w < 160 || h < 96) {
        return; // minimized or not laid out yet
    }

    const Kernel::Process* app = nullptr;
    const OoT3DAspectLayout* found = nullptr;
    for (const auto& process : system.Kernel().GetProcessList()) {
        if (!process || !process->codeset) {
            continue;
        }
        for (const auto& l : OOT3D_ASPECT_LAYOUTS) {
            if (process->codeset->program_id == l.title_id) {
                app = process.get();
                found = &l;
                break;
            }
        }
        if (app) {
            break;
        }
    }
    if (!app) {
        return;
    }
    char sig[sizeof(OOT3D_MOD_SIG)]{};
    if (!memory.IsValidVirtualAddress(*app, found->sig_addr + sizeof(sig) - 1) ||
        !memory.IsValidVirtualAddress(*app, found->var_addr + 3)) {
        return;
    }
    memory.ReadBlock(*app, found->sig_addr, sig, sizeof(sig));
    if (std::memcmp(sig, OOT3D_MOD_SIG, sizeof(sig)) != 0) {
        return; // the options mod is not loaded (yet)
    }

    const double ratio = static_cast<double>(w) / static_cast<double>(h);
    const OoT3DAspectPreset* best = nullptr;
    double best_diff = 1e9;
    for (const auto& preset : OOT3D_ASPECT_PRESETS) {
        const double diff = std::abs(std::log(ratio / preset.ratio));
        if (diff < best_diff) {
            best_diff = diff;
            best = &preset;
        }
    }
    u16 current[2]{};
    memory.ReadBlock(*app, found->var_addr, current, sizeof(current));
    // As the helper did: only overwrite something that looks like the setting (unset, or a sane
    // width/height), so a wrong address can never scribble over unrelated data.
    const bool sane = (current[0] == 0 && current[1] == 0) ||
                      (current[0] >= 320 && current[0] <= 5000 && current[1] >= 240 &&
                       current[1] <= 5000);
    if (sane && (current[0] != best->w || current[1] != best->h)) {
        const u16 wanted[2]{best->w, best->h};
        memory.WriteBlock(*app, found->var_addr, wanted, sizeof(wanted));
        LOG_INFO(HW_GPU, "OoT3D aspect: top screen {}x{} is {} -> mod set to {}x{} (was {}x{})", w,
                 h, best->name, best->w, best->h, current[0], current[1]);
    }
}
} // Anonymous namespace

bool GPU::UpdateFrameTiming() {
    const bool was_120hz = Core::PerfStats::vblank_rate_multiplier.load() == 2;
    const bool is_120hz = UpdateOoT3D120HzMode(impl->system, impl->memory, was_120hz);
    if (is_120hz != was_120hz) {
        Core::PerfStats::vblank_rate_multiplier.store(is_120hz ? 2 : 1);
        LOG_INFO(HW_GPU, "OoT3D 120 Hz VBlank mode {}", is_120hz ? "ON" : "OFF");
    }

    // Local change (2026-11-30): CPU boost for the 120 Hz mode. The game's whole update + draw does not always fit
    // into 1/120 s at the stock emulated CPU speed (heavy views fall to 60 pictures at half game speed). While the
    // 120 Hz mode is active the emulated CPU clock is at least OOT3D_120HZ_CPU_PERCENT. It is re-applied on every
    // VBlank because applying settings or loading a state resets the scale; the user's own setting comes back as
    // soon as the mode ends. Other titles and the 30 / 60 modes never get here. Env AZAHAR_OOT3D_120_CPU overrides
    // the percentage (100 = no boost) for tests.
    if (is_120hz) {
        static const u32 boost = [] {
            const char* e = std::getenv("AZAHAR_OOT3D_120_CPU");
            const int v = e ? std::atoi(e) : 0;
            return v >= 5 && v <= 400 ? static_cast<u32>(v) : OOT3D_120HZ_CPU_PERCENT;
        }();
        impl->timing.UpdateClockSpeed(
            std::max<u32>(Settings::values.cpu_clock_percentage.GetValue(), boost));
    } else if (was_120hz) {
        impl->timing.UpdateClockSpeed(Settings::values.cpu_clock_percentage.GetValue());
    }

    return is_120hz;
}

void GPU::VBlankCallback(std::uintptr_t user_data, s64 cycles_late) {
    // Signal to GSP that GPU interrupt has occurred
    impl->signal_interrupt(Service::GSP::InterruptId::PDC0, 0);
    impl->signal_interrupt(Service::GSP::InterruptId::PDC1, 0);

    // Present renderered frame.
    impl->renderer->SwapBuffers();

    // OoT3D aspect auto-detect (see above). Does nothing for other titles.
    UpdateOoT3DAspect(impl->system, impl->memory, impl->renderer->GetRenderWindow().GetFramebufferLayout());

    // OoT3D 120 Hz mode (see above). For every other title this is always false.
    const bool is_120hz = UpdateFrameTiming();

    // Reschedule recurrent event
    impl->timing.ScheduleEvent((is_120hz ? FRAME_TICKS / 2 : FRAME_TICKS) - cycles_late,
                               impl->vblank_event);
}

void GPU::RecreateRenderer(Frontend::EmuWindow& emu_window, Frontend::EmuWindow* secondary_window) {
    // Reset the renderer (this will destroy OpenGL resources)
    impl->renderer.reset();

    // Create a new renderer
    impl->renderer =
        VideoCore::CreateRenderer(emu_window, secondary_window, impl->pica, impl->system);
    impl->rasterizer = impl->renderer->Rasterizer();

    // Rebind the rasterizer to the PICA GPU
    impl->pica.BindRasterizer(impl->rasterizer);

    // Update the sw_blitter with the new rasterizer
    impl->sw_blitter = std::make_unique<SwRenderer::SwBlitter>(impl->memory, impl->rasterizer);

    // Re-apply per-game configuration and reload disk shader cache
    u64 program_id{};
    impl->system.GetAppLoader().ReadProgramId(program_id);
    ApplyPerProgramSettings(program_id);
    if (Settings::values.use_disk_shader_cache) {
        impl->renderer->Rasterizer()->LoadDefaultDiskResources(false, nullptr);
    }

    InvalidatePicaState();
}

void GPU::InvalidatePicaState() {
    // A retained renderer may contain uniforms and lookups from the future.
    impl->pica.dirty_regs.SetAllDirty();

    // Also mark shader setups as dirty so uniforms get re-uploaded and
    // stale pointers to the old rasterizer's JIT cache are cleared.
    impl->pica.vs_setup.uniforms_dirty = true;
    impl->pica.vs_setup.cached_shader = nullptr;
    impl->pica.gs_setup.uniforms_dirty = true;
    impl->pica.gs_setup.cached_shader = nullptr;

    // Mark all cached LUT/table state in pica as dirty
    impl->pica.lighting.lut_dirty = impl->pica.lighting.LutAllDirty;
    impl->pica.fog.lut_dirty = true;
    impl->pica.proctex.table_dirty = impl->pica.proctex.TableAllDirty;
}

void GPU::ReleaseRenderer() {
    // Just reset the renderer to release OpenGL resources
    // Don't null out rasterizer pointer as it will become dangling
    impl->renderer.reset();
    impl->sw_blitter.reset();
    LOG_INFO(HW_GPU, "Renderer released for context destroy");
}

template <class Archive>
void GPU::serialize(Archive& ar, const u32 file_version) {
    ar & impl->pica;
    if (Archive::is_loading::value) {
        right_eye_disabler->Reset();
        if (impl->system.rewind_loading) {
            InvalidatePicaState();
        }
    }
}

SERIALIZE_IMPL(GPU)

} // namespace VideoCore
