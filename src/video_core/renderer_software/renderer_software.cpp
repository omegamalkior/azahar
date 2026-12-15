// Copyright 2023-2025 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include "common/color.h"
#include "common/settings.h"
#include "core/core.h"
#include "video_core/gpu.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_software/renderer_software.h"

namespace SwRenderer {

RendererSoftware::RendererSoftware(Core::System& system, Pica::PicaCore& pica_,
                                   Frontend::EmuWindow& window)
    : VideoCore::RendererBase{system, window, nullptr}, memory{system.Memory()}, pica{pica_},
      rasterizer{memory, pica} {}

RendererSoftware::~RendererSoftware() = default;

void RendererSoftware::SwapBuffers() {
    system.perf_stats->StartSwap();
    PrepareRenderTarget();
    if (capture && Settings::values.rewind_enabled.GetValue() &&
        ++capture_counter >= capture_interval) {
        capture_counter = 0;
        // Match Qt's top / bottom layout. Only the left eye is shown there.
        const u32 rows = capture_height / 2;
        const u32 width = (rows * 5 / 3) & ~1u;
        const u32 lower = (rows * 4 / 3) & ~1u;
        const auto valid = [](const ScreenInfo& screen) {
            return screen.width && screen.height &&
                   screen.pixels.size() == std::size_t(screen.width) * screen.height * 4;
        };
        if (valid(back[0]) && valid(back[2])) {
            rewind_pixels.resize(width * capture_height * 4);
            const auto scale = [&](const ScreenInfo& screen, u32 y0, u32 cols) {
                for (u32 y = 0; y < rows; ++y) {
                    const auto* src = screen.pixels.data() +
                                      (y * screen.width / rows) * screen.height * 4;
                    auto* dst = rewind_pixels.data() + ((y + y0) * width + (width - cols) / 2) * 4;
                    for (u32 x = 0; x < cols; ++x) {
                        std::memcpy(dst + x * 4, src + (x * screen.height / cols) * 4, 4);
                    }
                }
            };
            scale(back[0], 0, width);
            scale(back[2], rows, lower);
            capture(rewind_pixels.data(), width, capture_height);
        }
    }
    {
        std::scoped_lock lock{screen_mutex};
        screen_infos.swap(back);
    }
    system.perf_stats->EndSwap();
    EndFrame();
}

void RendererSoftware::SetRewindCapture(RewindFrameSink sink, u32 max_height, u32 every) {
    capture_height = std::min(max_height, 480u) & ~3u;
    capture_interval = std::max(1u, every);
    capture_counter = 0;
    capture = capture_height >= 4 ? std::move(sink) : RewindFrameSink{};
    rewind_pixels.clear();
}

bool RendererSoftware::ShowRewindFrame(const u8* pixels, u32 width, u32 height) {
    if (!pixels || height < 4 || height > 480 || height % 4 ||
        width != ((height / 2 * 5 / 3) & ~1u)) {
        return false;
    }
    const u32 rows = height / 2;
    const auto unpack = [&](ScreenInfo& screen, u32 y0, u32 cols) {
        screen.width = rows;
        screen.height = cols;
        screen.pixels.resize(rows * cols * 4);
        for (u32 y = 0; y < rows; ++y) {
            const auto* src = pixels + ((y0 + y) * width + (width - cols) / 2) * 4;
            std::memcpy(screen.pixels.data() + y * cols * 4, src, cols * 4);
        }
    };
    unpack(back[0], 0, width);
    unpack(back[2], rows, (rows * 4 / 3) & ~1u);
    std::scoped_lock lock{screen_mutex};
    screen_infos.swap(back);
    return true;
}

void RendererSoftware::PrepareRenderTarget() {
    const auto& regs_lcd = pica.regs_lcd;
    for (u32 i = 0; i < 3; i++) {
        const u32 fb_id = i == 2 ? 1 : 0;

        const auto color_fill = fb_id == 0 ? regs_lcd.color_fill_top : regs_lcd.color_fill_bottom;
        LoadFBToScreenInfo(i, color_fill);
    }
}

void RendererSoftware::LoadFBToScreenInfo(int i, const Pica::ColorFill& color_fill) {
    const u32 fb_id = i == 2 ? 1 : 0;
    const auto& framebuffer = pica.regs.framebuffer_config[fb_id];
    auto& info = back[i];

    const PAddr framebuffer_addr =
        framebuffer.active_fb == 0 ? framebuffer.address_left1 : framebuffer.address_left2;
    const s32 bpp = Pica::BytesPerPixel(framebuffer.color_format);
    const u8* framebuffer_data = memory.GetPhysicalPointer(framebuffer_addr);

    const s32 pixel_stride = framebuffer.stride / bpp;
    info.height = framebuffer.height;
    info.width = pixel_stride;
    info.pixels.resize(info.width * info.height * 4);

    for (u32 y = 0; y < info.height; y++) {
        for (u32 x = 0; x < info.width; x++) {
            const u8* pixel = framebuffer_data + (y * pixel_stride + pixel_stride - 1 - x) * bpp;
            Common::Vec4 color = [&] {
                if (color_fill.is_enabled) {
                    return Common::Vec4<u8>(color_fill.color_r, color_fill.color_g,
                                            color_fill.color_b, 255);
                }

                switch (framebuffer.color_format) {
                case Pica::PixelFormat::RGBA8:
                    return Common::Color::DecodeRGBA8(pixel);
                case Pica::PixelFormat::RGB8:
                    return Common::Color::DecodeRGB8(pixel);
                case Pica::PixelFormat::RGB565:
                    return Common::Color::DecodeRGB565(pixel);
                case Pica::PixelFormat::RGB5A1:
                    return Common::Color::DecodeRGB5A1(pixel);
                case Pica::PixelFormat::RGBA4:
                    return Common::Color::DecodeRGBA4(pixel);
                }
                UNREACHABLE();
            }();
            const u32 output_offset = (x * info.height + y) * 4;
            u8* dest = info.pixels.data() + output_offset;
            std::memcpy(dest, color.AsArray(), sizeof(color));
        }
    }
}

} // namespace SwRenderer
