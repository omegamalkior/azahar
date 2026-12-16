// Copyright 2020-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <sstream>
#include <cryptopp/hex.h>
#include <fmt/ranges.h>
#include "common/archives.h"
#include "common/file_util.h"
#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "common/swap.h"
#include "common/zstd_compression.h"
#include "core/core.h"
#include "common/settings.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/memory.h"
#include "core/rewind_image.h"
#include "core/perf_stats.h"
#include "core/rewind.h"
#include "core/loader/loader.h"
#include "core/movie.h"
#include "core/savestate.h"
#include "network/network.h"

#ifdef HAVE_LIBRETRO
extern bool harness_allow_state_rev;
#endif

namespace Core {

#pragma pack(push, 1)
struct CSTHeader {
    std::array<u8, 4> filetype{};    /// Unique Identifier to check the file type (always "CST"0x1B)
    u64_le program_id{};             /// ID of the ROM being executed. Also called title_id
    std::array<u8, 20> revision{};   /// Git hash of the revision this savestate was created with
    u64_le time{};                   /// The time when this save state was created
    std::array<u8, 20> build_name{}; /// The build name (Canary/Nightly) with the version number
    u32_le zero{};                   /// Should be zero, just in case.
    std::array<u8, 20> build_version{}; /// Latest build version, used as compatibility.
    u32_le zero_2{};                    /// Should be zero, just in case.

    std::array<u8, 168> reserved{}; /// Make heading 256 bytes so it has consistent size
};
static_assert(sizeof(CSTHeader) == 256, "CSTHeader should be 256 bytes");
#pragma pack(pop)

constexpr std::array<u8, 4> header_magic_bytes{{'C', 'S', 'T', 0x1B}};

static std::string GetSaveStatePath(u64 program_id, u64 movie_id, u32 slot) {
    if (movie_id) {
        return fmt::format("{}{:016X}.movie{:016X}.{:02d}.cst",
                           FileUtil::GetUserPath(FileUtil::UserPath::StatesDir), program_id,
                           movie_id, slot);
    } else {
        return fmt::format("{}{:016X}.{:02d}.cst",
                           FileUtil::GetUserPath(FileUtil::UserPath::StatesDir), program_id, slot);
    }
}

static bool ValidateSaveState(const CSTHeader& header, SaveStateInfo& info, u64 program_id,
                              u64 movie_id) {
    const auto path = GetSaveStatePath(program_id, movie_id, info.slot);
    if (header.filetype != header_magic_bytes) {
        LOG_WARNING(Core, "Invalid save state file {}", path);
        return false;
    }
    info.time = header.time;

    if (header.program_id != program_id) {
        LOG_WARNING(Core, "Save state file isn't for the current game {}", path);
        return false;
    }
    const std::string revision = fmt::format("{:02x}", fmt::join(header.revision, ""));
    const std::string build_name =
        header.zero == 0 ? reinterpret_cast<const char*>(header.build_name.data()) : "";
    const std::string build_version =
        header.zero_2 == 0 ? reinterpret_cast<const char*>(header.build_version.data()) : "";

    if (revision == Common::g_scm_rev) {
        info.status = SaveStateInfo::ValidationStatus::OK;
    } else {
        info.build_name = build_name;
        info.build_version = build_version;

        info.status = Common::g_build_version == info.build_version
                          ? SaveStateInfo::ValidationStatus::RevisionMismatch
                          : SaveStateInfo::ValidationStatus::BuildMismatch;
    }
    return true;
}

std::vector<SaveStateInfo> ListSaveStates(u64 program_id, u64 movie_id) {
    std::vector<SaveStateInfo> result;
    result.reserve(SaveStateSlotCount);
    for (u32 slot = 0; slot <= SaveStateSlotCount; ++slot) {
        const auto path = GetSaveStatePath(program_id, movie_id, slot);
        if (!FileUtil::Exists(path)) {
            continue;
        }

        SaveStateInfo info;
        info.slot = slot;

        FileUtil::IOFile file(path, "rb");
        if (!file) {
            LOG_ERROR(Core, "Could not open file {}", path);
            continue;
        }
        CSTHeader header;
        if (file.GetSize() < sizeof(header)) {
            LOG_ERROR(Core, "File too small {}", path);
            continue;
        }
        if (file.ReadBytes(&header, sizeof(header)) != sizeof(header)) {
            LOG_ERROR(Core, "Could not read from file {}", path);
            continue;
        }
        if (!ValidateSaveState(header, info, program_id, movie_id)) {
            continue;
        }

        result.emplace_back(std::move(info));
    }
    return result;
}

SaveStateInfo GetSaveStateInfo(u64 program_id, u64 movie_id, u32 slot) {
    SaveStateInfo info{};
    info.slot = std::numeric_limits<u32>::max();

    const auto path = GetSaveStatePath(program_id, movie_id, slot);
    if (!FileUtil::Exists(path)) {
        return info;
    }

    FileUtil::IOFile file(path, "rb");
    if (!file) {
        LOG_ERROR(Core, "Could not open file {}", path);
        return info;
    }
    CSTHeader header;
    if (file.GetSize() < sizeof(header)) {
        LOG_ERROR(Core, "File too small {}", path);
        return info;
    }
    if (file.ReadBytes(&header, sizeof(header)) != sizeof(header)) {
        LOG_ERROR(Core, "Could not read from file {}", path);
        return info;
    }
    if (ValidateSaveState(header, info, program_id, movie_id)) {
        info.slot = slot;
    }
    return info;
}

void System::SaveState(u32 slot) const {
    if (app_loader) {
        if (!app_loader->SupportsSaveStates()) {
            throw std::runtime_error("Savestates are not supported by the current application "
                                     "loader (Artic Base).");
        }
    }

    std::ostringstream sstream{std::ios_base::binary};
    // Serialize
    oarchive oa{sstream};
    oa&* this;

    const std::string& str{sstream.str()};
    const auto data = std::span<const u8>{reinterpret_cast<const u8*>(str.data()), str.size()};
    auto buffer = Common::Compression::CompressDataZSTDDefault(data);

    const u64 movie_id = movie.GetCurrentMovieID();
    const auto path = GetSaveStatePath(title_id, movie_id, slot);
    if (!FileUtil::CreateFullPath(path)) {
        throw std::runtime_error("Could not create path " + path);
    }

    FileUtil::IOFile file(path, "wb");
    if (!file) {
        throw std::runtime_error("Could not open file " + path);
    }

    CSTHeader header{};
    header.filetype = header_magic_bytes;
    header.program_id = title_id;
    std::string rev_bytes;
    CryptoPP::StringSource ss(Common::g_scm_rev, true,
                              new CryptoPP::HexDecoder(new CryptoPP::StringSink(rev_bytes)));
    std::memcpy(header.revision.data(), rev_bytes.data(), sizeof(header.revision));
    header.time = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
    const std::string build_fullname = Common::g_build_fullname;
    std::memset(header.build_name.data(), 0, sizeof(header.build_name));
    std::memcpy(header.build_name.data(), build_fullname.c_str(),
                std::min(build_fullname.length(), sizeof(header.build_name) - 1));

    if (file.WriteBytes(&header, sizeof(header)) != sizeof(header) ||
        file.WriteBytes(buffer.data(), buffer.size()) != buffer.size()) {
        throw std::runtime_error("Could not write to file " + path);
    }
}

void System::LoadState(u32 slot) {
    if (app_loader) {
        if (!app_loader->SupportsSaveStates()) {
            throw std::runtime_error("Savestates are not supported by the current application "
                                     "loader (Artic Base)");
        }
    }
    auto room_member = Network::GetRoomMember().lock();
    if (room_member && room_member->IsConnected()) {
        throw std::runtime_error("Unable to load while connected to multiplayer");
    }

    const u64 movie_id = movie.GetCurrentMovieID();
    const auto path = GetSaveStatePath(title_id, movie_id, slot);

    std::vector<u8> decompressed;
    {
        std::vector<u8> buffer(FileUtil::GetSize(path) - sizeof(CSTHeader));

        FileUtil::IOFile file(path, "rb");

        // load header
        CSTHeader header;
        if (file.ReadBytes(&header, sizeof(header)) != sizeof(header)) {
            throw std::runtime_error("Could not read from file at " + path);
        }

        // validate header
        SaveStateInfo info;
        info.slot = slot;
        if (!ValidateSaveState(header, info, title_id, movie_id) ||
            info.status == SaveStateInfo::ValidationStatus::BuildMismatch) {
            throw std::runtime_error("Invalid savestate");
        }

        if (file.ReadBytes(buffer.data(), buffer.size()) != buffer.size()) {
            throw std::runtime_error("Could not read from file at " + path);
        }
        decompressed = Common::Compression::DecompressDataZSTD(buffer);
    }
    std::istringstream sstream{
        std::string{reinterpret_cast<char*>(decompressed.data()), decompressed.size()},
        std::ios_base::binary};
    decompressed.clear();

    // Deserialize
    iarchive ia{sstream};
    ia&* this;
}

std::vector<u8> System::SaveStateBuffer() const {
    std::ostringstream sstream{std::ios_base::binary};
    // Serialize
    oarchive oa{sstream};
    oa&* this;

    const std::string& str{sstream.str()};
    const auto data = std::span<const u8>{reinterpret_cast<const u8*>(str.data()), str.size()};
    auto buffer = Common::Compression::CompressDataZSTDDefault(data);

    CSTHeader header{};
    header.filetype = header_magic_bytes;
    header.program_id = title_id;
    std::string rev_bytes;
    CryptoPP::StringSource ss(Common::g_scm_rev, true,
                              new CryptoPP::HexDecoder(new CryptoPP::StringSink(rev_bytes)));
    std::memcpy(header.revision.data(), rev_bytes.data(), sizeof(header.revision));
    header.time = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
    const std::string build_fullname = Common::g_build_fullname;
    std::memset(header.build_name.data(), 0, sizeof(header.build_name));
    std::memcpy(header.build_name.data(), build_fullname.c_str(),
                std::min(build_fullname.length(), sizeof(header.build_name) - 1));

    const std::string build_version = Common::g_build_version;
    std::memset(header.build_version.data(), 0, sizeof(header.build_version));
    std::memcpy(header.build_version.data(), build_version.c_str(),
                std::min(build_version.length(), sizeof(header.build_version) - 1));

    std::vector<u8> result((u8*)&header, (u8*)&header + sizeof(header));
    std::copy(buffer.begin(), buffer.end(), std::back_inserter(result));

    return result;
}

bool System::LoadStateBuffer(std::vector<u8> buffer) {
    CSTHeader header;

    if (buffer.size() < sizeof(header)) {
        LOG_ERROR(Core, "Save state too small");
        return false;
    }

    header = *((CSTHeader*)buffer.data());

    if (header.filetype != header_magic_bytes) {
        LOG_ERROR(Core, "Invalid save state");
        return false;
    }

    if (header.program_id != title_id) {
        LOG_ERROR(Core, "Save state isn't for the current game");
        return false;
    }
    std::string revision = fmt::format("{:02x}", fmt::join(header.revision, ""));
#ifdef HAVE_LIBRETRO
    // OoT3D harness (2026-11-29): the headless test host may load states of an older revision
    if (revision != Common::g_scm_rev && !harness_allow_state_rev) {
#else
    if (revision != Common::g_scm_rev) {
#endif
        LOG_ERROR(Core,
                  "Save state file created from a different revision (core: {}, savestate: {})",
                  Common::g_scm_rev, revision);
        return false;
    }

    std::vector<u8> state(buffer.begin() + sizeof(CSTHeader), buffer.end());
    auto decompressed = Common::Compression::DecompressDataZSTD(state);

    std::istringstream sstream{
        std::string{reinterpret_cast<char*>(decompressed.data()), decompressed.size()},
        std::ios_base::binary};
    decompressed.clear();

    // Deserialize
    iarchive ia{sstream};
    ia&* this;

    return true;
}

namespace {
// Local change (2026-12-11): uncompressed in-memory (de)serialization for rewind.
// Only internal rewind captures use this stream. The file save-state
// format is independent. Omit full zero blocks before copying into a
// snapshot and before sending it to the compressor. A span describes
// literal bytes followed by a run of zeros in the logical stream.
struct RewindSpan {
    u64 literal;
    u64 zero;
};
static constexpr std::array<u8, 16384> ZeroBlock{};

class VectorOutBuf : public std::streambuf {
public:
    explicit VectorOutBuf(std::vector<u8>& v_) : v{v_} {
        v.resize(sizeof(RewindSpan));
    }

    // These banks cannot change during a synchronous rewind save. Check
    // their zero blocks alongside the timing, CPU and service archives.
    // Keep the original span order and only reuse a scan of the exact bank.
    void ScanBanks(Memory::MemorySystem& memory, RewindMem::ImageComparison& comparison) {
        vram = memory.GetPhysicalPointer(Memory::VRAM_PADDR);
        if (Settings::values.is_new_3ds.GetValue()) {
            extra = memory.GetPhysicalPointer(Memory::N3DS_EXTRA_RAM_PADDR);
        }
        try {
            scan_banks = std::async(std::launch::async, [this, &comparison] {
                comparison.Compare();
                const auto scan = [](const u8* p, auto& mask) {
                    if (!p) return;
                    for (auto& zero : mask) {
                        zero = std::memcmp(p, ZeroBlock.data(), ZeroBlock.size()) == 0;
                        p += ZeroBlock.size();
                    }
                };
                scan(vram, vram_zero);
                scan(extra, extra_zero);
            });
        } catch (const std::system_error&) {
            // Fall back to checking inline when the worker is unavailable.
            vram = extra = nullptr;
        }
    }

    void Finish() {
        CloseSpan(0);
    }

protected:
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        if (n <= 0) {
            return 0;
        }
        const auto* begin = reinterpret_cast<const u8*>(s);
        const auto* end = begin + n;
        const u8* mask = nullptr;
        if (begin == vram && n == Memory::VRAM_SIZE) {
            mask = vram_zero.data();
        } else if (begin == extra && n == Memory::N3DS_EXTRA_RAM_SIZE) {
            mask = extra_zero.data();
        }
        if (mask && scan_banks.valid()) {
            scan_banks.get();
        }
        const auto blank = [mask, start = begin](const u8* p) {
            if (mask) {
                return mask[(p - start) / ZeroBlock.size()] != 0;
            }
            return std::memcmp(p, ZeroBlock.data(), ZeroBlock.size()) == 0;
        };
        const auto* scan = begin;
        while (end - scan >= static_cast<std::ptrdiff_t>(ZeroBlock.size())) {
            if (!blank(scan)) {
                scan += ZeroBlock.size();
                continue;
            }
            if (begin != scan) {
                v.insert(v.end(), begin, scan);
            }
            begin = scan;
            do {
                scan += ZeroBlock.size();
            } while (end - scan >= static_cast<std::ptrdiff_t>(ZeroBlock.size()) &&
                     blank(scan));
            CloseSpan(static_cast<u64>(scan - begin));
            header = v.size();
            v.resize(header + sizeof(RewindSpan));
            begin = scan;
        }
        if (begin != end) {
            v.insert(v.end(), begin, end);
        }
        return n;
    }
    int_type overflow(int_type c) override {
        if (!traits_type::eq_int_type(c, traits_type::eof())) {
            v.push_back(static_cast<u8>(c));
        }
        return traits_type::not_eof(c);
    }

private:
    void CloseSpan(u64 zeros) {
        const RewindSpan span{v.size() - header - sizeof(RewindSpan), zeros};
        std::memcpy(v.data() + header, &span, sizeof(span));
    }

    std::vector<u8>& v;
    std::size_t header = 0;
    const u8* vram = nullptr;
    const u8* extra = nullptr;
    std::array<u8, Memory::VRAM_SIZE / ZeroBlock.size()> vram_zero{};
    std::array<u8, Memory::N3DS_EXTRA_RAM_SIZE / ZeroBlock.size()> extra_zero{};
    // Declared last so a failed serialization joins before destroying the maps.
    std::future<void> scan_banks;
};

class MemInBuf : public std::streambuf {
public:
    MemInBuf(const u8* p, std::size_t n, std::function<void()> next)
        : input{p}, remaining{n}, service{std::move(next)} {}

protected:
    int_type underflow() override {
        if (gptr() != egptr()) {
            return traits_type::to_int_type(*gptr());
        }
        if (!zeros) {
            if (remaining < sizeof(RewindSpan)) {
                return traits_type::eof();
            }
            RewindSpan span;
            std::memcpy(&span, input, sizeof(span));
            input += sizeof(span);
            remaining -= sizeof(span);
            if (span.literal > remaining || (!span.literal && !span.zero)) {
                return traits_type::eof();
            }
            zeros = span.zero;
            if (span.literal) {
                char* b = const_cast<char*>(reinterpret_cast<const char*>(input));
                setg(b, b, b + span.literal);
                input += span.literal;
                remaining -= span.literal;
                return traits_type::to_int_type(*gptr());
            }
        }
        const auto n = std::min<u64>(zeros, ZeroBlock.size());
        char* b = const_cast<char*>(reinterpret_cast<const char*>(ZeroBlock.data()));
        setg(b, b, b + n);
        zeros -= n;
        return traits_type::to_int_type(*gptr());
    }

    // Boost reads through sgetn. During an internal rewind, service the
    // stream on the emulation thread even in a large service object graph.
    std::streamsize xsgetn(char* dst, std::streamsize size) override {
        if (service && (++reads % 32 == 0 || size >= 16384)) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last >= std::chrono::milliseconds(1)) {
                service();
                // Do not let a slow present consume the next work interval.
                last = std::chrono::steady_clock::now();
            }
        }
        return std::streambuf::xsgetn(dst, size);
    }

private:
    const u8* input;
    std::size_t remaining;
    u64 zeros = 0;
    std::function<void()> service;
    unsigned int reads = 0;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
} // namespace

void System::SerializeRaw(std::vector<u8>& out) const {
    out.clear();
    const bool prepare = rewind_serializing && PerfStats::vblank_rate_multiplier.load() == 2;
    // The first archive initializes program_image on this thread. Only compare
    // a previously populated image, and keep the exact CodeSet alive until
    // the buffer joins its scanner, including on exceptional exits.
    const auto* saved = Memory::rewind_tables ? Memory::rewind_tables->program_image : nullptr;
    std::shared_ptr<Kernel::CodeSet> source;
    if (prepare && saved && !saved->empty() && kernel) {
        if (const auto current = kernel->GetCurrentProcess()) {
            source = current->codeset;
        }
    }
    RewindMem::ImageComparison comparison{source ? &source->memory : nullptr, saved};
    VectorOutBuf buf{out};
    if (prepare) {
        buf.ScanBanks(*memory, comparison);
    }
    std::ostream os{&buf};
    {
        oarchive oa{os};
        oa&* this;
    }
    buf.Finish();
}

void System::DeserializeRaw(const u8* data, std::size_t size) {
    std::function<void()> service;
    if (rewind_loading && rewind && rewind->preparing && !rewind->finishing) {
        service = [this] { rewind->ServiceArchive(rewind_held.load()); };
    }
    MemInBuf buf{data, size, std::move(service)};
    std::istream is{&buf};
    iarchive ia{is};
    ia&* this;
}

} // namespace Core
