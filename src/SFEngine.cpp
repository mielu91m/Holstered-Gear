#include "PCH.h"

#include "SFEngine.h"

#include "Logger.h"
#include "SceneGraph.h"
#include "SlotManager.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>

// Starfield ships every gun's own world model as a stub; the visible weapon is
// composed from the OMOD part models. The loader below is the engine's own
// path-based NIF loader (BSModelDB request), taken from the 1.16.244 image.
namespace
{
    constexpr std::uintptr_t kLoadNifRva = 0x2429C00ull;

    constexpr std::ptrdiff_t kFormIDOffset   = 0x28;
    constexpr std::ptrdiff_t kFormTypeOffset = 0x2E;
    constexpr std::uint8_t   kFormTypeOMOD   = 0x98;

    std::uintptr_t ModuleBase()
    {
        static const std::uintptr_t base =
            reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
        return base;
    }

    bool IsReadable(const void* a_ptr, std::size_t a_size)
    {
        if (!a_ptr || a_size == 0) {
            return false;
        }
        const auto start = reinterpret_cast<std::uintptr_t>(a_ptr);
        if (start < 0x10000) {
            return false;
        }
        MEMORY_BASIC_INFORMATION mbi{};
        if (!::VirtualQuery(a_ptr, &mbi, sizeof(mbi))) {
            return false;
        }
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
            return false;
        }
        const auto regionEnd =
            reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        return start + a_size <= regionEnd;
    }

    // One VirtualQuery instead of one per field: VirtualQuery is unusually
    // expensive inside the game process, so scans clamp to the mapped region
    // once and guard the raw reads with SEH.
    std::size_t ReadableSpan(const void* a_ptr, std::size_t a_max)
    {
        if (!a_ptr || a_max == 0) {
            return 0;
        }
        const auto start = reinterpret_cast<std::uintptr_t>(a_ptr);
        if (start < 0x10000) {
            return 0;
        }
        MEMORY_BASIC_INFORMATION mbi{};
        if (!::VirtualQuery(a_ptr, &mbi, sizeof(mbi))) {
            return 0;
        }
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
            return 0;
        }
        const auto regionEnd = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        const auto avail = regionEnd > start ? regionEnd - start : 0;
        return static_cast<std::size_t>(std::min<std::uintptr_t>(avail, a_max));
    }

    bool LooksPrintable(const char* a_str, int a_maxLen)
    {
        if (!a_str || !IsReadable(a_str, 2)) {
            return false;
        }
        __try {
            for (int i = 0; i < a_maxLen; ++i) {
                const auto c = static_cast<unsigned char>(a_str[i]);
                if (c == 0) {
                    return i > 0;
                }
                if (c < 32 || c > 126) {
                    return false;
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Starfield ships its own RTTI (the stock MSVC locator is absent, so the
    // type-descriptor walk always failed). NiObject::GetRTTI returns an object
    // whose first word is the class name, which is what SceneGraph uses too.
    // Never returns null: std::format throws on a null string argument.
    const char* RttiName(const void* a_object)
    {
        if (!a_object) {
            return "?";
        }
        __try {
            auto* rtti = static_cast<RE::NiObject*>(const_cast<void*>(a_object))->GetRTTI();
            if (!rtti) {
                return "?";
            }
            const auto* name = *reinterpret_cast<const char* const*>(rtti);
            return LooksPrintable(name, 96) ? name : "?";
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return "?";
        }
    }

    bool LooksLikeObject(const void* a_object)
    {
        if (!a_object) {
            return false;
        }
        __try {
            return static_cast<RE::NiObject*>(const_cast<void*>(a_object))->GetRTTI() != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool LooksLikeNifPath(const char* a_path)
    {
        if (!a_path || !IsReadable(a_path, 5)) {
            return false;
        }
        __try {
            std::size_t len = 0;
            while (len < 260 && a_path[len]) {
                const unsigned char c = static_cast<unsigned char>(a_path[len]);
                if (c < 32 || c > 126) {
                    return false;
                }
                ++len;
            }
            if (len < 5) {
                return false;
            }
            const char* tail = a_path + len - 4;
            return tail[0] == '.' &&
                   (tail[1] | 0x20) == 'n' && (tail[2] | 0x20) == 'i' && (tail[3] | 0x20) == 'f';
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // The model DB caches one node per resource path. A spelling that still
    // resolves to the same file may miss that cache and force a fresh parse,
    // which is the only way to get a private, attachable copy of a part.
    void MakePathVariant(int a_kind, const char* a_path, char* a_out, std::size_t a_cap)
    {
        if (!a_path || !a_out || a_cap < 8) {
            return;
        }
        std::size_t o = 0;
        const auto  put = [&](char c) {
            if (o + 1 < a_cap) {
                a_out[o++] = c;
            }
        };
        switch (a_kind) {
            case 1:  // forward slashes
                for (std::size_t i = 0; a_path[i]; ++i) {
                    put(a_path[i] == '\\' ? '/' : a_path[i]);
                }
                break;
            case 2:  // current-directory segment
                put('.');
                put('\\');
                for (std::size_t i = 0; a_path[i]; ++i) {
                    put(a_path[i]);
                }
                break;
            case 3: {  // round trip through the first directory
                const char* slash = std::strchr(a_path, '\\');
                if (!slash) {
                    return;
                }
                const auto head = static_cast<std::size_t>(slash - a_path) + 1;
                for (std::size_t i = 0; i < head; ++i) {
                    put(a_path[i]);
                }
                put('.');
                put('.');
                put('\\');
                for (std::size_t i = head; a_path[i]; ++i) {
                    put(a_path[i]);
                }
                break;
            }
            case 4:  // trailing dot resolves to the same file on Windows
                for (std::size_t i = 0; a_path[i]; ++i) {
                    put(a_path[i]);
                }
                put('.');
                break;
            case 5:  // doubled separators
                for (std::size_t i = 0; a_path[i]; ++i) {
                    put(a_path[i]);
                    if (a_path[i] == '\\' && a_path[i + 1] != '\\') {
                        put('\\');
                    }
                }
                break;
            case 6:  // trailing space: Win32 ignores it, the cache key may not
                for (std::size_t i = 0; a_path[i]; ++i) {
                    put(a_path[i]);
                }
                put(' ');
                break;
            case 7: {  // upper-case file name: case-sensitive cache key
                const char* slash = std::strrchr(a_path, '\\');
                const auto  head = slash ? static_cast<std::size_t>(slash - a_path) + 1 : 0;
                for (std::size_t i = 0; i < head; ++i) {
                    put(a_path[i]);
                }
                for (std::size_t i = head; a_path[i]; ++i) {
                    put(static_cast<char>(std::toupper(static_cast<unsigned char>(a_path[i]))));
                }
                break;
            }
            case 8:  // explicit archive prefix: a different resource key
                for (const char* p = "meshes\\"; *p; ++p) {
                    put(*p);
                }
                for (std::size_t i = 0; a_path[i]; ++i) {
                    put(a_path[i]);
                }
                break;
            case 9:  // prefix with different case
                for (const char* p = "Meshes\\"; *p; ++p) {
                    put(*p);
                }
                for (std::size_t i = 0; a_path[i]; ++i) {
                    put(a_path[i]);
                }
                break;
            default:
                return;
        }
        a_out[o] = 0;
    }

    bool IsOMODForm(std::uintptr_t a_ptr)
    {
        const auto ptr = reinterpret_cast<const void*>(a_ptr);
        if (!ptr || (a_ptr & 7) != 0 || !IsReadable(ptr, 0x90)) {
            return false;
        }
        const auto* bytes = static_cast<const std::byte*>(ptr);
        if (*reinterpret_cast<const std::uint8_t*>(bytes + kFormTypeOffset) != kFormTypeOMOD) {
            return false;
        }
        const auto id = *reinterpret_cast<const std::uint32_t*>(bytes + kFormIDOffset);
        return id != 0 && id != 0xFFFFFFFFu;
    }

    // BSFixedString is a handle into the shared string pool: the field is not a
    // char*, only c_str() resolves it. Reading it as a raw pointer is why the
    // OMOD model paths never matched. Takes the field address rather than a
    // hardcoded offset - TESForm grew to 0x38 and every Mod component shifted.
    bool CopyFixedString(const void* a_field, char* a_buf, std::size_t a_cap)
    {
        if (!a_field || a_cap == 0) {
            return false;
        }
        __try {
            const auto* path = static_cast<const RE::BSFixedString*>(a_field)->c_str();
            if (!path) {
                return false;
            }
            std::size_t len = 0;
            for (; len + 1 < a_cap && path[len]; ++len) {
                const auto c = static_cast<unsigned char>(path[len]);
                if (c < 32 || c > 126) {
                    return false;
                }
                a_buf[len] = path[len];
            }
            a_buf[len] = 0;
            return len > 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void AddPartUnique(std::vector<RE::BGSMod::Attachment::Mod*>& a_out,
                       RE::BGSMod::Attachment::Mod*                  a_mod)
    {
        if (!a_mod || a_out.size() >= 24) {
            return;
        }
        if (std::find(a_out.begin(), a_out.end(), a_mod) == a_out.end()) {
            a_out.push_back(a_mod);
        }
    }

    void CollectPartMods(RE::BGSMod::Attachment::Mod*                a_mod,
                         std::vector<RE::BGSMod::Attachment::Mod*>& a_out,
                         int                                        a_depth)
    {
        if (!a_mod || a_depth > 4) {
            return;
        }
        if (!IsOMODForm(reinterpret_cast<std::uintptr_t>(a_mod))) {
            return;
        }
        AddPartUnique(a_out, a_mod);
        const auto* includeData = a_mod->data.includes.data();
        const auto  includeCount = a_mod->data.includes.size();
        if (!includeData || includeCount == 0 || includeCount > 24 ||
            !IsReadable(includeData, includeCount * sizeof(RE::BGSMod::Attachment::Mod::Data::Include))) {
            return;
        }
        for (std::uint32_t i = 0; i < includeCount; ++i) {
            if (auto* included = includeData[i].mod) {
                CollectPartMods(included, a_out, a_depth + 1);
            }
        }
    }

    // Entries of BGSObjectInstanceExtra's BSTArray<Include>: {Mod*, level,
    // flags, pad}, 16 bytes each.
    int ReadIncludeMods(const void* a_data, std::uint32_t a_size, std::uintptr_t* a_out, int a_cap)
    {
        int n = 0;
        const auto* base = static_cast<const std::byte*>(a_data);
        __try {
            for (std::uint32_t i = 0; i < a_size && n < a_cap; ++i) {
                const auto mod = *reinterpret_cast<const std::uintptr_t*>(base + i * 16);
                if (mod) {
                    a_out[n++] = mod;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return n;
    }

    bool ReadWord(const void* a_base, std::ptrdiff_t a_offset, std::uintptr_t& a_value)
    {
        __try {
            a_value = *reinterpret_cast<const std::uintptr_t*>(
                static_cast<const std::byte*>(a_base) + a_offset);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool ReadFloat(const void* a_base, std::ptrdiff_t a_offset, float& a_value)
    {
        __try {
            a_value = *reinterpret_cast<const float*>(
                static_cast<const std::byte*>(a_base) + a_offset);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // An unparented node can still be grafted; the model DB templates are.
    bool IsFreeNode(RE::NiAVObject* a_obj)
    {
        std::uintptr_t parent = 0;
        return a_obj && ReadWord(a_obj, 0x120, parent) && parent == 0;
    }

    // Header of one extra-data node: chain link, type, and - for the
    // object-instance extra - the installed mod array.
    bool ReadExtraHeader(const void* a_node, std::uint8_t& a_type, std::uint32_t& a_size,
                         std::uint32_t& a_cap, std::uintptr_t& a_data, std::uintptr_t& a_next)
    {
        __try {
            const auto* bytes = static_cast<const std::byte*>(a_node);
            a_type = *reinterpret_cast<const std::uint8_t*>(bytes + 0x12);
            a_next = *reinterpret_cast<const std::uintptr_t*>(bytes + 0x08);
            if (a_type == static_cast<std::uint8_t>(RE::ExtraDataType::kObjectInstance)) {
                a_size = *reinterpret_cast<const std::uint32_t*>(bytes + 0x18);
                a_cap  = *reinterpret_cast<const std::uint32_t*>(bytes + 0x1C);
                a_data = *reinterpret_cast<const std::uintptr_t*>(bytes + 0x20);
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Starfield keeps an instance's installed OMODs in the object-instance
    // extra (type 0x33). CommonLibSF exposes no members for it, but the
    // BSTArray<Include> sits at +0x18 right after the extra header.
    void CollectInstanceMods(RE::ExtraDataList*                          a_extra,
                             std::uint32_t                               a_formID,
                             std::vector<RE::BGSMod::Attachment::Mod*>& a_out)
    {
        if (!a_extra || !IsReadable(a_extra, 0x28)) {
            return;
        }
        std::uintptr_t node = 0;
        if (!ReadWord(a_extra, 0x08, node)) {
            return;
        }
        for (int guard = 0; node && guard < 64; ++guard) {
            if (!IsReadable(reinterpret_cast<const void*>(node), 0x28)) {
                break;
            }
            std::uint8_t   type    = 0;
            std::uint32_t  size    = 0;
            std::uint32_t  cap     = 0;
            std::uintptr_t rawData = 0;
            std::uintptr_t next    = 0;
            if (!ReadExtraHeader(reinterpret_cast<const void*>(node), type, size, cap, rawData, next)) {
                break;
            }

            if (type == static_cast<std::uint8_t>(RE::ExtraDataType::kObjectInstance) &&
                rawData && size > 0 && size <= 64 && cap >= size) {
                const auto span = ReadableSpan(
                    reinterpret_cast<const void*>(rawData), static_cast<std::size_t>(size) * 16);
                const auto count = static_cast<std::uint32_t>(span / 16);
                std::uintptr_t found[64]{};
                const auto     got = ReadIncludeMods(
                    reinterpret_cast<const void*>(rawData), count, found, 64);
                for (int i = 0; i < got; ++i) {
                    if (IsOMODForm(found[i])) {
                        AddPartUnique(
                            a_out, reinterpret_cast<RE::BGSMod::Attachment::Mod*>(found[i]));
                    }
                }
                VF_VLOG("weapon {:08X}: object-instance extra lists {} mod(s), {} usable",
                    a_formID, size, got);
            }
            node = next;
        }
    }

    void LogNameAt(const void* a_obj, std::uint32_t a_formID, const char* a_tag,
                   std::ptrdiff_t a_offset)
    {
        char name[128]{};
        CopyFixedString(static_cast<const std::byte*>(a_obj) + a_offset, name, sizeof(name));
        VF_VLOG("weapon {:08X}: {} {:p} class '{}' name@+0x{:X} '{}'", a_formID, a_tag, a_obj,
            RttiName(a_obj), static_cast<int>(a_offset), name);
    }

    int ReadChildren(const RE::NiAVObject* a_obj, std::uintptr_t* a_out, int a_cap);

    // Node summary while composing weapon parts. Starfield scene units are
    // metres, so the translate below is also the scale check for slot offsets.
    void LogNodeBrief(RE::NiAVObject* a_obj, std::uint32_t a_formID, const char* a_tag)
    {
        const auto*  bytes = static_cast<const std::byte*>(static_cast<const void*>(a_obj));
        std::uint64_t refs = 0;
        std::uint64_t flags = 0;
        float        tx = 0, ty = 0, tz = 0, scale = 1;
        __try {
            refs = *reinterpret_cast<const std::uint64_t*>(bytes + 0x08);
            flags = *reinterpret_cast<const std::uint64_t*>(bytes + offsetof(RE::NiAVObject, flags));
            tx = *reinterpret_cast<const float*>(bytes + 0x70);
            ty = *reinterpret_cast<const float*>(bytes + 0x74);
            tz = *reinterpret_cast<const float*>(bytes + 0x78);
            scale = *reinterpret_cast<const float*>(bytes + 0x7C);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        char label[128]{};
        CopyFixedString(bytes + offsetof(RE::NiObjectNET, name), label, sizeof(label));
        std::uintptr_t kids[8]{};
        const int      childCount = ReadChildren(a_obj, kids, 8);
        VF_VLOG("weapon {:08X}: {} '{}' {:p} class '{}' flags 0x{:X} refs {} local ({:.3f},{:.3f},{:.3f}) s={:.2f} children {}",
            a_formID, a_tag, label, static_cast<const void*>(a_obj), RttiName(a_obj), flags, refs,
            tx, ty, tz, scale, childCount);
        for (int i = 0; i < childCount; ++i) {
            auto* child = reinterpret_cast<RE::NiAVObject*>(kids[i]);
            char  cname[128]{};
            CopyFixedString(
                static_cast<const std::byte*>(static_cast<const void*>(child)) +
                    offsetof(RE::NiObjectNET, name),
                cname, sizeof(cname));
            VF_VLOG("weapon {:08X}:   {}[{}] '{}' class '{}'", a_formID, a_tag, i, cname,
                RttiName(child));
        }
    }

    // One line per node: name, local offset and the local axes that matter for
    // weapon alignment (Y = bore, Z = top). Used on every loaded OMOD root so
    // a test run shows the space each part is authored in.
    void LogNodeLocal(RE::NiAVObject* a_obj, std::uint32_t a_formID, const char* a_tag)
    {
        if (!a_obj) {
            return;
        }
        const auto* bytes = static_cast<const std::byte*>(static_cast<const void*>(a_obj));
        char        name[128]{};
        CopyFixedString(bytes + offsetof(RE::NiObjectNET, name), name, sizeof(name));
        float tx = 0, ty = 0, tz = 0, s = 1;
        float yx = 0, yy = 1, yz = 0, zx = 0, zy = 0, zz = 1;
        __try {
            tx = *reinterpret_cast<const float*>(bytes + 0x70);
            ty = *reinterpret_cast<const float*>(bytes + 0x74);
            tz = *reinterpret_cast<const float*>(bytes + 0x78);
            s = *reinterpret_cast<const float*>(bytes + 0x7C);
            yx = *reinterpret_cast<const float*>(bytes + 0x50);
            yy = *reinterpret_cast<const float*>(bytes + 0x54);
            yz = *reinterpret_cast<const float*>(bytes + 0x58);
            zx = *reinterpret_cast<const float*>(bytes + 0x60);
            zy = *reinterpret_cast<const float*>(bytes + 0x64);
            zz = *reinterpret_cast<const float*>(bytes + 0x68);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        VF_VLOG("weapon {:08X}: {} '{}' {:p} t({:.3f},{:.3f},{:.3f}) s={:.2f} Y({:.2f},{:.2f},{:.2f}) Z({:.2f},{:.2f},{:.2f})",
            a_formID, a_tag, name, static_cast<const void*>(a_obj), tx, ty, tz, s, yx, yy, yz,
            zx, zy, zz);
    }

    // Connect points live as NiExtraData on a part's root node. Their in-memory
    // layout is not in the headers, so dump the extras container and the
    // objects it points to for a couple of parts per session to decode it.
    void ProbeExtras(const RE::NiAVObject* a_node, std::uint32_t a_formID, const char* a_tag)
    {
        std::uintptr_t raw[6]{};
        for (int i = 0; i < 6; ++i) {
            ReadWord(a_node, 0x20 + i * 8, raw[i]);
        }

        std::uintptr_t packed = raw[1];
        std::string    hex;
        for (int i = 0; i < 6; ++i) {
            hex += std::format("{:016X} ", raw[i]);
        }
        VF_VLOG("weapon {:08X}: {} net+20 words {} (count {} cap {})", a_formID, a_tag, hex,
            static_cast<unsigned>(packed & 0xFFFF), static_cast<unsigned>((packed >> 16) & 0xFFFF));

        // The extras list may be inline (SSE-style extra array) or wrapped in a
        // container object. Dump whichever objects the words point at.
        for (int i = 0; i < 3; ++i) {
            const auto ptr = raw[i];
            if (ptr < 0x10000 || (ptr & 7) != 0 ||
                !IsReadable(reinterpret_cast<const void*>(ptr), 0x30)) {
                continue;
            }
            const auto* obj = reinterpret_cast<const void*>(ptr);
            std::string inner;
            for (int k = 0; k < 6; ++k) {
                std::uintptr_t w = 0;
                ReadWord(obj, k * 8, w);
                inner += std::format("{:016X} ", w);
            }
            VF_VLOG("weapon {:08X}: {} obj[{}] {:p} class '{}' words {}", a_formID, a_tag, i, obj,
                RttiName(obj), inner);
            LogNameAt(obj, a_formID, a_tag, offsetof(RE::NiObjectNET, name));
            for (int k = 0; k < 6; ++k) {
                std::uintptr_t w = 0;
                if (!ReadWord(obj, k * 8, w) || w < 0x10000 || (w & 7) != 0 ||
                    !IsReadable(reinterpret_cast<const void*>(w), 0x30)) {
                    continue;
                }
                const auto* innerObj = reinterpret_cast<const void*>(w);
                LogNameAt(innerObj, a_formID, a_tag, offsetof(RE::NiObjectNET, name));
            }
        }
    }

    // The shipped NiNode header's child array does not match the runtime
    // object (SceneGraph reads it at 0x138), so walk the verified offsets.
    int ReadChildren(const RE::NiAVObject* a_obj, std::uintptr_t* a_out, int a_cap)
    {
        int count = 0;
        __try {
            const auto* node = static_cast<const std::byte*>(static_cast<const void*>(a_obj));
            auto*       base = *reinterpret_cast<std::uintptr_t* const*>(node + 0x138);
            const auto  size = *reinterpret_cast<const std::uint16_t*>(node + 0x142);
            const auto  maxSize = *reinterpret_cast<const std::uint16_t*>(node + 0x140);
            if (!base || size > maxSize) {
                return 0;
            }
            for (std::uint16_t i = 0; i < size && count < a_cap; ++i) {
                if (base[i]) {
                    a_out[count++] = base[i];
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
        return count;
    }

    void LogPartTree(RE::NiAVObject* a_root, std::uint32_t a_formID, const char* a_tag)
    {
        RE::NiAVObject* stack[32]{};
        int             depth[32]{};
        std::uintptr_t  kids[32]{};
        int             count = 1;
        stack[0] = a_root;
        int lines = 0;
        while (count > 0 && lines < 14) {
            auto* obj = stack[--count];
            const int d = depth[count];
            ++lines;
            char name[128]{};
            CopyFixedString(
                static_cast<const std::byte*>(static_cast<const void*>(obj)) +
                    offsetof(RE::NiObjectNET, name),
                name, sizeof(name));
            const int childCount = ReadChildren(obj, kids, 32);
            VF_VLOG("weapon {:08X}: {} node '{}' class '{}' children {}", a_formID, a_tag, name,
                RttiName(static_cast<const void*>(obj)), childCount);
            if (d >= 3) {
                continue;
            }
            for (int i = childCount - 1; i >= 0 && count < 32; --i) {
                if (kids[i]) {
                    stack[count] = reinterpret_cast<RE::NiAVObject*>(kids[i]);
                    depth[count] = d + 1;
                    ++count;
                }
            }
        }
    }

    // Public BSModelDB load helper at 0x2429C00 (1.16.244): bool
    // LoadModel(const char* path, NiAVObject** out). The function one level
    // down returns a model-DB resource; this wrapper resolves its NiAVObject
    // and hands back a reference for the caller.
    bool CallLoader(const char* a_path, void** a_raw, int* a_exception = nullptr)
    {
        if (a_exception) {
            *a_exception = 0;
        }
        __try {
            using load_t = bool (*)(const char*, void**);
            auto fn = reinterpret_cast<load_t>(ModuleBase() + kLoadNifRva);
            return fn(a_path, a_raw);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (a_exception) {
                *a_exception = static_cast<int>(GetExceptionCode());
            }
            return false;
        }
    }

    bool LoadNif(const char* a_path, RE::NiPointer<RE::NiAVObject>& a_out, bool* a_reported = nullptr,
                 int* a_refs = nullptr, int* a_exception = nullptr)
    {
        a_out.reset();
        if (a_refs) {
            *a_refs = 0;
        }
        if (a_exception) {
            *a_exception = 0;
        }
        if (!a_path || !*a_path) {
            return false;
        }
        void*      raw = nullptr;
        const bool called = CallLoader(a_path, &raw, a_exception);
        if (a_reported) {
            *a_reported = called;
        }
        auto* obj = static_cast<RE::NiAVObject*>(raw);
        if (!called || !obj || !LooksLikeObject(obj)) {
            return false;
        }
        std::uintptr_t refs = 0;
        ReadWord(obj, 0x08, refs);
        if (a_refs) {
            *a_refs = static_cast<int>(refs);
        }
        a_out.reset(obj);     // take our own reference
        obj->DecRefCount();   // drop the one the loader handed over
        return true;
    }

    // The model DB caches one node per path and hands the same pointer to
    // every caller. The function one level below takes a resource path
    // ("meshes\\...") and may parse a fresh tree each time; this probe loads
    // the same part twice so the log shows whether it can.
    bool CallInnerLoader(const char* a_path, void** a_out)
    {
        __try {
            using load_t = bool (*)(const char*, void**);
            auto fn = reinterpret_cast<load_t>(ModuleBase() + 0x2429B20ull);
            return fn(a_path, a_out);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void ProbeInnerLoader(const char* a_path, std::uint32_t a_formID)
    {
        static int probed = 0;
        if (probed >= 2) {
            return;
        }
        ++probed;
        const std::string full = std::format("meshes\\{}", a_path);
        void*             res1 = nullptr;
        void*             res2 = nullptr;
        const bool        ok1 = CallInnerLoader(full.c_str(), &res1);
        const bool        ok2 = CallInnerLoader(full.c_str(), &res2);
        std::uintptr_t obj1 = 0;
        std::uintptr_t obj2 = 0;
        if (res1) {
            ReadWord(res1, 0x20, obj1);
        }
        if (res2) {
            ReadWord(res2, 0x20, obj2);
        }
        VF_VLOG("weapon {:08X}: inner loader '{}' ok {}/{} res {:p}/{:p} obj {:p}/{:p} {}",
            a_formID, full, ok1, ok2, res1, res2, reinterpret_cast<void*>(obj1),
            reinterpret_cast<void*>(obj2), obj1 && obj1 == obj2 ? "shared" : "distinct");
    }

    // The engine mounts every OMOD part under a socket it creates in the parent
    // part's node tree ('P-Barrel' and friends) at the connect-point transform
    // authored in the NIF. Those transforms are not reachable through the
    // headers, so they are learned once from the engine's own assembled drawn
    // weapon and replayed here. Sockets are keyed by weapon form and mod
    // configuration: the player can carry two instances of the same weapon with
    // different OMODs, and learning one must not invalidate the other. Each
    // capture bumps that configuration's revision so built displays rebuild.
    struct WeaponPlacements
    {
        std::unordered_map<std::string, RE::NiTransform> bySuffix;
        std::uint32_t                                    revision{ 0 };
    };

    std::mutex g_placementMutex;
    std::unordered_map<std::uint32_t, std::unordered_map<std::uint64_t, WeaponPlacements>>
                    g_placements;
    std::uint32_t   g_placementSerial = 0;

    // The sockets are a property of the part models, not of the session, so
    // they are kept next to the INI. Without this every restart showed the
    // receiver-only stub until each weapon was drawn again.
    std::filesystem::path PlacementCachePath()
    {
        return std::filesystem::current_path() /
               "Data\\SFSE\\Plugins\\HolsteredGear\\Placements.ini";
    }

    static void WritePlacementCacheLocked()
    {
        std::string out = "; learned OMOD sockets: [formID:modhash] Hash=<mod hash>, part=matrix13\r\n";
        for (const auto& [formID, configs] : g_placements) {
            for (const auto& [hash, weapon] : configs) {
                // Without a hash the set cannot be matched to an instance, so
                // it would never be replayed.
                if (weapon.bySuffix.empty() || !hash) {
                    continue;
                }
                out += std::format("[{:08X}:{}]\r\nHash={}\r\n", formID, hash, hash);
                for (const auto& [suffix, x] : weapon.bySuffix) {
                    out += std::format(
                        "{}={},{},{},{},{},{},{},{},{},{},{},{},{}\r\n", suffix,
                        x.rotate.entry[0].x, x.rotate.entry[0].y, x.rotate.entry[0].z,
                        x.rotate.entry[1].x, x.rotate.entry[1].y, x.rotate.entry[1].z,
                        x.rotate.entry[2].x, x.rotate.entry[2].y, x.rotate.entry[2].z,
                        x.translate.x, x.translate.y, x.translate.z, x.scale);
                }
                out += "\r\n";
            }
        }
        const auto  path = PlacementCachePath();
        const auto  tmp  = path.string() + ".tmp";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            if (!f) {
                return;
            }
            f.write(out.data(), static_cast<std::streamsize>(out.size()));
            if (!f) {
                return;
            }
        }
        ::MoveFileExA(tmp.c_str(), path.string().c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    bool EqualsNoCase(std::string_view a_left, std::string_view a_right)
    {
        if (a_left.size() != a_right.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a_left.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(a_left[i])) !=
                std::tolower(static_cast<unsigned char>(a_right[i]))) {
                return false;
            }
        }
        return true;
    }

    bool StartsWithNoCase(std::string_view a_str, std::string_view a_prefix)
    {
        return a_str.size() >= a_prefix.size() &&
               EqualsNoCase(a_str.substr(0, a_prefix.size()), a_prefix);
    }

    std::string ToLower(std::string a_str)
    {
        for (char& c : a_str) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return a_str;
    }

    std::string NodeNameOf(const RE::NiAVObject* a_obj)
    {
        if (!a_obj) {
            return {};
        }
        char name[128]{};
        CopyFixedString(
            reinterpret_cast<const std::byte*>(static_cast<const void*>(a_obj)) +
                offsetof(RE::NiObjectNET, name),
            name, sizeof(name));
        return name;
    }

    // A model-DB template can only be parented once. When the node is already
    // inside one of our own slot displays, waiting will never free it, so the
    // second slot must skip that part instead of retrying forever.
    static bool HeldByDisplay(RE::NiAVObject* a_obj)
    {
        for (auto* node = a_obj ? a_obj->parent : nullptr; node; node = node->parent) {
            if (StartsWithNoCase(NodeNameOf(node), "HG_Slot")) {
                return true;
            }
        }
        return false;
    }

    // 'ap_gun_Barrel' -> 'barrel'; the engine names that part's socket P-Barrel.
    bool AttachSuffix(RE::BGSMod::Attachment::Mod* a_mod, std::string& a_out)
    {
        const char* id =
            a_mod && a_mod->attachPoint ? a_mod->attachPoint->GetFormEditorID() : nullptr;
        if (!id || !*id) {
            return false;
        }
        std::string_view str = id;
        constexpr std::string_view kPrefix = "ap_gun_";
        if (StartsWithNoCase(str, kPrefix)) {
            str.remove_prefix(kPrefix.size());
        }
        if (str.empty()) {
            return false;
        }
        a_out = ToLower(std::string(str));
        return true;
    }

    // Rows are images of the local axes, so a point transforms as v * M and
    // composing 'first' with 'then' multiplies first * then.
    RE::NiMatrix3 MultiplyRows(const RE::NiMatrix3& a_first, const RE::NiMatrix3& a_then)
    {
        RE::NiMatrix3 out;
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                out.entry[r][c] = a_first.entry[r].x * a_then.entry[0][c] +
                                  a_first.entry[r].y * a_then.entry[1][c] +
                                  a_first.entry[r].z * a_then.entry[2][c];
            }
            out.entry[r].w = 0.0f;
        }
        return out;
    }

    RE::NiPoint3 RotatePoint(const RE::NiPoint3& a_point, const RE::NiMatrix3& a_matrix)
    {
        return RE::NiPoint3{
            a_point.x * a_matrix.entry[0].x + a_point.y * a_matrix.entry[1].x +
                a_point.z * a_matrix.entry[2].x,
            a_point.x * a_matrix.entry[0].y + a_point.y * a_matrix.entry[1].y +
                a_point.z * a_matrix.entry[2].y,
            a_point.x * a_matrix.entry[0].z + a_point.y * a_matrix.entry[1].z +
                a_point.z * a_matrix.entry[2].z };
    }

    // A node's transform applied first, its parent's second: the engine's
    // world = local then parent.
    RE::NiTransform ComposeChildThenParent(const RE::NiTransform& a_child,
                                           const RE::NiTransform& a_parent)
    {
        RE::NiTransform out;
        out.rotate = MultiplyRows(a_child.rotate, a_parent.rotate);
        out.scale = a_child.scale * a_parent.scale;
        out.translate =
            RotatePoint(a_child.translate, a_parent.rotate) * a_parent.scale + a_parent.translate;
        return out;
    }

    // The stub receiver NIF carries the mount nodes the engine grafts onto:
    // 'P-Barrel', 'P-Mag', ... with the connect-point transform already
    // authored, and some families name them semantically ('Scope',
    // 'Magazine'). A configuration that has never been drawn has no captured
    // socket, so these nodes are the fallback that keeps the display whole.
    static RE::NiAVObject* FindCloneMount(RE::NiAVObject* a_root, const std::string& a_suffix)
    {
        if (!a_root || a_suffix.empty()) {
            return nullptr;
        }
        std::vector<std::string> names{ "P-" + a_suffix };
        if (a_suffix == "mag") {
            names = { "P-Mag", "P-Magazine", "Magazine", "Magazine01" };
        } else if (a_suffix == "scope") {
            names = { "P-Scope", "P-Sight", "P-Sights", "Scope", "Sight", "Sights" };
        } else if (a_suffix == "muzzle") {
            names = { "P-Muzzle", "Muzzle" };
        } else if (a_suffix == "grip") {
            names = { "P-Grip", "P-Stock", "Grip", "Stock" };
        } else if (a_suffix == "barrel") {
            names = { "P-Barrel", "Barrel" };
        } else if (a_suffix == "foregrip") {
            names = { "P-Foregrip", "Foregrip" };
        } else if (a_suffix == "laser") {
            names = { "P-Laser", "Laser" };
        } else if (a_suffix == "receiver") {
            names = { "P-Receiver" };
        }
        RE::NiAVObject* stack[256]{};
        int             count = 1;
        stack[0] = a_root;
        while (count > 0) {
            auto*      obj  = stack[--count];
            const auto name = NodeNameOf(obj);
            for (const auto& candidate : names) {
                if (EqualsNoCase(name, candidate)) {
                    return obj;
                }
            }
            std::uintptr_t kids[32]{};
            const int      n = ReadChildren(obj, kids, 32);
            for (int i = 0; i < n && count < 256; ++i) {
                if (kids[i]) {
                    stack[count++] = reinterpret_cast<RE::NiAVObject*>(kids[i]);
                }
            }
        }
        return nullptr;
    }

    static bool TransformRelativeToRoot(RE::NiAVObject* a_node, RE::NiAVObject* a_root,
                                        RE::NiTransform& a_out)
    {
        if (!a_node || !a_root) {
            return false;
        }
        RE::NiTransform xform;
        xform.MakeIdentity();
        auto* cur   = a_node;
        int   steps = 0;
        while (cur && cur != a_root && steps < 64) {
            xform = ComposeChildThenParent(xform, cur->local);
            cur   = cur->parent;
            ++steps;
        }
        if (cur != a_root) {
            return false;
        }
        a_out = xform;
        return true;
    }

    std::uint64_t HashModIDs(std::vector<RE::BGSMod::Attachment::Mod*> a_mods)
    {
        std::vector<std::uint32_t> ids;
        ids.reserve(a_mods.size());
        for (auto* mod : a_mods) {
            if (mod) {
                ids.push_back(mod->GetFormID());
            }
        }
        // The containers behind embedded/instance mods have no guaranteed
        // iteration order, so the hash must not depend on it.
        std::sort(ids.begin(), ids.end());
        std::uint64_t hash = 1469598103934665603ull;
        for (const auto id : ids) {
            hash ^= id;
            hash *= 1099511628211ull;
        }
        return hash;
    }

    // The exact mod configuration always wins. Two instances of the same form
    // with different OMODs only get their sockets learned when each one is
    // drawn, so an unknown configuration falls back to the most recently
    // learned set of that form: attach points live on the parent part, and a
    // part of the same kind mounts at the same socket regardless of barrel or
    // stock choice.
    bool LookupPlacement(std::uint32_t a_formID, std::uint64_t a_hash,
                         const std::string& a_suffix, RE::NiTransform& a_out)
    {
        std::lock_guard lock(g_placementMutex);
        const auto weapon = g_placements.find(a_formID);
        if (weapon == g_placements.end()) {
            return false;
        }
        const auto exact = weapon->second.find(a_hash);
        if (exact != weapon->second.end()) {
            const auto it = exact->second.bySuffix.find(a_suffix);
            if (it != exact->second.bySuffix.end()) {
                a_out = it->second;
                return true;
            }
        }
        const WeaponPlacements* best = nullptr;
        for (const auto& [hash, cfg] : weapon->second) {
            const auto it = cfg.bySuffix.find(a_suffix);
            if (it != cfg.bySuffix.end() && (!best || cfg.revision > best->revision)) {
                best = &cfg;
                a_out = it->second;
            }
        }
        return best != nullptr;
    }

    // A drawn weapon only carries the mods it is actually built with; the
    // instance's collection can name several more. Once the sockets are known
    // that set is authoritative: anything without a socket is not mounted and
    // must not be grafted at the origin.
    bool PlacementSetKnown(std::uint32_t a_formID, std::uint64_t a_hash)
    {
        std::lock_guard lock(g_placementMutex);
        const auto it = g_placements.find(a_formID);
        if (it == g_placements.end()) {
            return false;
        }
        const auto exact = it->second.find(a_hash);
        if (exact != it->second.end() && !exact->second.bySuffix.empty()) {
            return true;
        }
        for (const auto& [hash, cfg] : it->second) {
            if (!cfg.bySuffix.empty()) {
                return true;
            }
        }
        return false;
    }

    // A part model the model DB already handed to another display cannot be
    // parented twice. Path spellings that still resolve to the same file can
    // miss the model-DB cache and parse a private tree instead; try them all.
    static bool LoadPrivatePartCopy(const char* a_path, RE::NiPointer<RE::NiAVObject>& a_out)
    {
        for (int kind = 1; kind <= 9; ++kind) {
            char alt[320]{};
            MakePathVariant(kind, a_path, alt, sizeof(alt));
            if (!alt[0] || std::strcmp(alt, a_path) == 0) {
                continue;
            }
            RE::NiPointer<RE::NiAVObject> priv;
            int                           refs = 0;
            if (!LoadNif(alt, priv, nullptr, &refs)) {
                continue;
            }
            if (priv && priv->GetAsNiNode() && IsFreeNode(priv.get())) {
                a_out = std::move(priv);
                return true;
            }
        }
        return false;
    }

    int AttachWeaponParts(RE::TESObjectWEAP*    a_weap,
                          RE::TBO_InstanceData* a_instance,
                          RE::ExtraDataList*    a_extra,
                          RE::NiAVObject*       a_root,
                          int*                  a_parts,
                          std::vector<RE::NiPointer<RE::NiAVObject>>* a_attached,
                          std::vector<std::string>*                    a_failedPaths,
                          int*                                         a_busy)
    {
        if (a_busy) {
            *a_busy = 0;
        }
        if (!a_weap || !a_root) {
            return 0;
        }
        auto* rootNode = a_root->GetAsNiNode();
        if (!rootNode) {
            return 0;
        }

        const auto formID = a_weap->GetFormID();
        int        failed = 0;

        std::vector<RE::BGSMod::Attachment::Mod*> mods;
        if (a_weap->embeddedWeaponMod) {
            CollectPartMods(a_weap->embeddedWeaponMod, mods, 0);
        }
        CollectInstanceMods(a_extra, formID, mods);
        if (mods.empty()) {
            VF_VLOG("weapon {:08X}: no OMOD parts found", formID);
            return 0;
        }

        const std::uint64_t partHash = HashModIDs(mods);
        // The mod mounts (P-Scope, P-Grip, P-Barrel, ...) live inside the
        // receiver model, not in the stub clone. Attaching the receiver first
        // lets every part without a learned socket mount at the receiver's own
        // mount node, so a weapon that was never drawn still assembles.
        std::stable_sort(mods.begin(), mods.end(), [](auto* a, auto* b) {
            std::string sa, sb;
            if (a) {
                AttachSuffix(a, sa);
            }
            if (b) {
                AttachSuffix(b, sb);
            }
            return sa == "receiver" && sb != "receiver";
        });
        RE::NiAVObject* receiverRoot = nullptr;
        static int      g_probedParts = 0;
        for (auto* mod : mods) {
            char path[260]{};
            if (!CopyFixedString(&mod->model, path, sizeof(path)) || !LooksLikeNifPath(path)) {
                char name[128]{};
                CopyFixedString(&mod->name, name, sizeof(name));
                VF_VLOG("weapon {:08X}: OMOD {:08X} '{}' has no model", formID, mod->GetFormID(), name);
                continue;
            }
            if (Slots::g_verboseLog && g_probedParts == 0) {
                VF_VLOG("weapon {:08X}: Mod layout model +0x{:X} name +0x{:X} data +0x{:X}",
                    formID,
                    static_cast<int>(reinterpret_cast<const std::byte*>(&mod->model) -
                                     reinterpret_cast<const std::byte*>(mod)),
                    static_cast<int>(reinterpret_cast<const std::byte*>(&mod->name) -
                                     reinterpret_cast<const std::byte*>(mod)),
                    static_cast<int>(reinterpret_cast<const std::byte*>(&mod->data) -
                                     reinterpret_cast<const std::byte*>(mod)));
            }
            char modName[128]{};
            CopyFixedString(&mod->name, modName, sizeof(modName));
            VF_VLOG("weapon {:08X}: OMOD {:08X} '{}' model '{}'", formID, mod->GetFormID(), modName, path);
            std::string suffix;
            AttachSuffix(mod, suffix);
            // The engine hangs every part on a socket it creates at the
            // receiver; the display replays the socket transform learned from
            // the drawn weapon. A part attached without one lands at the clone
            // origin and the gun reads as a pile of pieces, so it waits for
            // the draw that captures the sockets.
            RE::NiTransform placement;
            placement.MakeIdentity();
            bool placed = suffix == "receiver";
            if (!placed && !suffix.empty()) {
                placed = LookupPlacement(formID, partHash, suffix, placement);
            }
            RE::NiAVObject* cloneMount = nullptr;
            if (!placed && suffix != "receiver") {
                // Nothing captured for this configuration yet; the mount node
                // the clone ships with is the connect point a draw would have
                // recorded.
                cloneMount = FindCloneMount(a_root, suffix);
                if (cloneMount) {
                    placed = TransformRelativeToRoot(cloneMount, a_root, placement);
                }
                // The receiver model carries the real mounts; the clone is
                // only the receiver stub. It is attached at the clone origin,
                // so its node transforms are already in display space.
                if (!placed && receiverRoot) {
                    cloneMount = FindCloneMount(receiverRoot, suffix);
                    if (cloneMount) {
                        placed = TransformRelativeToRoot(receiverRoot, a_root, placement);
                    }
                }
            }
            if (!placed && suffix != "receiver") {
                VF_VLOG("weapon {:08X}: part '{}' ('{}') has no socket yet{}; skipping",
                    formID, path, suffix.empty() ? "?" : suffix.c_str(),
                    PlacementSetKnown(formID, partHash) ? "" : " (draw the weapon once)");
                continue;
            }
            RE::NiPointer<RE::NiAVObject> part;
            bool                          reported = false;
            int                           refs = 0;
            int                           code = 0;
            if (!LoadNif(path, part, &reported, &refs, &code)) {
                // The public wrapper refuses while the resource is mounted
                // elsewhere (a nearby NPC's weapon, the player's own model).
                // The inner resource loader can hand back the very nodes that
                // model uses — grafting those tore the display apart and left
                // the drawn weapon without its model — so the slot simply
                // waits for the mount to go away.
                ++failed;
                if (code) {
                    VF_VLOG("weapon {:08X}: OMOD model '{}' loader raised 0x{:08X}", formID, path, code);
                } else if (!reported) {
                    VF_VLOG("weapon {:08X}: OMOD model '{}' loader failed", formID, path);
                } else {
                    VF_VLOG("weapon {:08X}: OMOD model '{}' returned null", formID, path);
                }
                if (a_failedPaths) {
                    a_failedPaths->emplace_back(path);
                }
                continue;
            }
            auto* partNode = part->GetAsNiNode();
            VF_VLOG("weapon {:08X}: part '{}' -> {:p} class '{}' refs {} node {}",
                formID, path, static_cast<const void*>(part.get()), RttiName(part.get()), refs,
                partNode != nullptr);
            if (!partNode || partNode->parent) {
                const bool heldByUs = partNode && HeldByDisplay(partNode);
                // The node is in use: by a twin display of the same family, by
                // the game's own weapon model, or by a nearby actor. A path
                // spelling that misses the model-DB cache may still parse a
                // private tree, which is the only way to mount it here.
                RE::NiPointer<RE::NiAVObject> priv;
                if (LoadPrivatePartCopy(path, priv)) {
                    VF_VLOG("weapon {:08X}: OMOD model '{}' is in use; parsed a private copy",
                        formID, path);
                    part     = std::move(priv);
                    partNode = part->GetAsNiNode();
                } else if (heldByUs) {
                    if (a_busy) {
                        ++*a_busy;
                    }
                    VF_VLOG("weapon {:08X}: OMOD model '{}' is held by another display; skipping",
                        formID, path);
                    continue;
                } else {
                    if (partNode) {
                        ++failed;
                    }
                    VF_VLOG("weapon {:08X}: OMOD model '{}' is not a free node", formID, path);
                    if (a_failedPaths) {
                        a_failedPaths->emplace_back(path);
                    }
                    continue;
                }
            }
            // A repeat load returning the same pointer means the path loader
            // hands out the shared model-DB object; parenting it would steal a
            // node other objects still render. The cache keys on the path
            // string, so a case-variant path usually misses it and parses a
            // private copy of the same model.
            bool shared = false;
            {
                RE::NiPointer<RE::NiAVObject> twin;
                LoadNif(path, twin);
                shared = twin && twin.get() == part.get();
                twin.reset();
            }
            for (int kind = 1; kind <= 9 && shared; ++kind) {
                char alt[300]{};
                MakePathVariant(kind, path, alt, sizeof(alt));
                if (!alt[0] || std::strcmp(alt, path) == 0) {
                    continue;
                }
                RE::NiPointer<RE::NiAVObject> priv;
                int                           privRefs = 0;
                const bool                    loaded = LoadNif(alt, priv, nullptr, &privRefs);
                if (loaded && priv.get() != part.get() && priv->GetAsNiNode() &&
                    IsFreeNode(priv.get())) {
                    VF_VLOG("weapon {:08X}: private copy via variant {} '{}' -> {:p} refs {}",
                        formID, kind, alt, static_cast<const void*>(priv.get()), privRefs);
                    part = std::move(priv);
                    shared = false;
                    refs = privRefs;
                } else {
                    VF_VLOG("weapon {:08X}: variant {} '{}' loaded {} ptr {} free {}", formID,
                        kind, alt, loaded, static_cast<const void*>(priv.get()),
                        loaded && IsFreeNode(priv.get()));
                }
            }
            if (shared) {
                ProbeInnerLoader(path, formID);
                // A parentless template can still be grafted for display. The
                // model DB clones templates when its own objects need them, and
                // a template that something else already renders is caught by
                // the parent check above, so nothing visible is stolen here.
                // The last owner may have left it culled, which would keep the
                // display invisible.
                if ((part->flags & 1) != 0) {
                    part->flags &= ~1ull;
                    VF_VLOG("weapon {:08X}: OMOD model '{}' was culled; showing the template", formID, path);
                }
                VF_VLOG("weapon {:08X}: OMOD model '{}' is a shared template; attaching it", formID, path);
            }
            if (Slots::g_verboseLog && g_probedParts < 2) {
                ++g_probedParts;
                LogNodeBrief(part.get(), formID, path);
                ProbeExtras(part.get(), formID, path);
            }
            // The engine places a part by its attach-point keywords; a flat
            // attach to the display root only lines up when the model happens
            // to be authored in weapon space. Log the keywords so the mapping
            // to the receiver's named nodes can be decoded from a test run.
            if (Slots::g_verboseLog) {
                const char* ap = mod->attachPoint ? mod->attachPoint->GetFormEditorID() : nullptr;
                std::string parents;
                for (auto* kw : mod->attachParents) {
                    if (!kw) {
                        continue;
                    }
                    if (!parents.empty()) {
                        parents += ',';
                    }
                    const char* id = kw->GetFormEditorID();
                    parents += id ? id : "?";
                }
                VF_VLOG("weapon {:08X}: part '{}' attach point '{}' parents [{}]", formID, path,
                    ap ? ap : "", parents);
            }
            LogNodeLocal(part.get(), formID, "part-root");
            // A shared template is the game's own node: clearing its flags or
            // dropping its collision object would damage every weapon built
            // from it. Only private copies may be hardened.
            SceneGraph::CloneStats partStats{};
            if (!shared) {
                partStats = SceneGraph::HardenClone(part.get());
            }
            // The receiver roots the assembly at the clone origin; every other
            // part replays the socket transform resolved above.
            if (suffix != "receiver") {
                part->local = placement;
            }
            if (Slots::g_verboseLog) {
                VF_VLOG("weapon {:08X}: part '{}' socket '{}' placed t({:.3f},{:.3f},{:.3f}) s={:.2f}{}",
                    formID, path, suffix.empty() ? "?" : suffix.c_str(),
                    placement.translate.x, placement.translate.y,
                    placement.translate.z, placement.scale,
                    cloneMount ? " (clone mount)" : "");
            }
            // A successful path variant swapped in a private copy above; the
            // attach must use that copy, not the shared template it replaced.
            partNode = part->GetAsNiNode();
            if (!partNode || !SceneGraph::Attach(rootNode, partNode)) {
                VF_VLOG("weapon {:08X}: OMOD model '{}' did not attach", formID, path);
                if (a_failedPaths) {
                    a_failedPaths->emplace_back(path);
                }
                ++failed;
                continue;
            }
            if (a_parts) {
                ++*a_parts;
            }
            if (a_attached) {
                a_attached->push_back(part);
            }
            if (suffix == "receiver") {
                receiverRoot = partNode;
            }
            VF_VLOG("weapon {:08X}: part '{}' attached ({} node(s))", formID, path, partStats.nodes);
        }
        return failed;
    }
}

namespace SFEngine
{
    // The animation graph announces every weapon state change itself
    // ("weaponDraw" / "weaponSheathe" and friends), which is far more reliable
    // than guessing from parked geometry. This sink only reports the names
    // for now; the log tells which spellings the game uses.
    static bool HasI(const char* a_text, const char* a_needle)
    {
        if (!a_text || !a_needle || !*a_needle) {
            return false;
        }
        const std::size_t len = std::strlen(a_needle);
        for (const char* p = a_text; *p; ++p) {
            if (_strnicmp(p, a_needle, len) == 0) {
                return true;
            }
        }
        return false;
    }

    // SEH needs its own frames without objects requiring unwinding (C2712).
    static bool ReadEventNameGuarded(const void* a_field, char* a_out, std::size_t a_cap)
    {
        __try {
            CopyFixedString(a_field, a_out, a_cap);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool GetAnimManagerGuarded(RE::IAnimationGraphManagerHolder* a_holder,
        RE::BSTSmartPointer<RE::BSAnimationGraphManager>* a_out)
    {
        __try {
            return a_holder->GetAnimationGraphManagerImpl(*a_out);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static void (*g_weaponDrawnCallback)()  = nullptr;
    static void (*g_weaponSheathCallback)() = nullptr;

    struct AnimEventSink : public RE::BSTEventSink<RE::BSAnimationGraphEvent>
    {
        RE::BSEventNotifyControl ProcessEvent(const RE::BSAnimationGraphEvent& a_event,
            RE::BSTEventSource<RE::BSAnimationGraphEvent>*) override
        {
            // Layout measured from the game: event name at +0x8, payload at
            // +0x10 (e.g. 'SoundPlay' + 'FST_Foley_ArmorType_Walk').
            char name[96]{};
            const auto* base = reinterpret_cast<const std::byte*>(static_cast<const void*>(&a_event));
            if (!ReadEventNameGuarded(base + 0x08, name, sizeof(name)) || !name[0]) {
                return RE::BSEventNotifyControl::kContinue;
            }
            // Weapon state changes are the whole point; everything else only
            // shows up while the log is verbose and the name is new.
            static int noise = 0;
            if (HasI(name, "weapon") || HasI(name, "draw") || HasI(name, "sheath")) {
                VF_VLOG("anim event weapon '{}'", name);
            } else if (Slots::g_verboseLog && noise < 30) {
                // Footsteps and idle flavours fire constantly; a short sample
                // is enough to keep the log cheap.
                ++noise;
                VF_VLOG("anim event sample '{}'", name);
            }
            if (g_weaponDrawnCallback &&
                (std::strcmp(name, "weaponDraw") == 0 || std::strcmp(name, "BeginWeaponDraw") == 0)) {
                g_weaponDrawnCallback();
            } else if (g_weaponSheathCallback &&
                       (std::strcmp(name, "weaponSheathe") == 0 ||
                           std::strcmp(name, "BeginWeaponSheathe") == 0 ||
                           std::strcmp(name, "weaponSheatheInterrupt") == 0)) {
                g_weaponSheathCallback();
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };
    static AnimEventSink     g_animSink;
    static std::atomic<bool> g_animSinkAttached{ false };

    void SetWeaponAnimCallbacks(void (*a_draw)(), void (*a_sheathe)())
    {
        g_weaponDrawnCallback  = a_draw;
        g_weaponSheathCallback = a_sheathe;
    }

    void AttachAnimSink()
    {
        // Graphs are swapped on draws/equips; called periodically, so every
        // new source gets the sink too.
        static std::set<const void*> registered;
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) {
            return;
        }
        auto* holder = static_cast<RE::IAnimationGraphManagerHolder*>(player);
        RE::BSTSmartPointer<RE::BSAnimationGraphManager> mgr;
        const bool ok = GetAnimManagerGuarded(holder, &mgr);
        if (!ok || !mgr) {
            return;
        }
        if (mgr->graphs.size() == 0) {
            return;
        }
        int added = 0;
        for (std::uint32_t i = 0; i < mgr->graphs.size(); ++i) {
            auto* graph = mgr->graphs[i].get();
            if (!graph || registered.contains(static_cast<const void*>(graph))) {
                continue;
            }
            static_cast<RE::BSTEventSource<RE::BSAnimationGraphEvent>*>(graph)->RegisterSink(&g_animSink);
            registered.insert(static_cast<const void*>(graph));
            ++added;
        }
        if (added) {
            g_animSinkAttached.store(true);
            VF_VLOG("animation event sink attached to {} new graph(s) ({} total)", added,
                registered.size());
        }
    }

    static long long NowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    static RE::NiAVObject* GetActor3DRaw(RE::TESObjectREFR* a_ref)
    {
        using get3d_t = void(RE::TESObjectREFR*, void*);
        auto** vtable = *reinterpret_cast<void***>(a_ref);
        auto   fn = reinterpret_cast<get3d_t*>(vtable[0xAC]);
        std::uintptr_t out = 0;
        fn(a_ref, &out);
        return reinterpret_cast<RE::NiAVObject*>(out);
    }

    static RE::NiAVObject* GetLoaded3D(RE::TESObjectREFR* a_ref)
    {
        auto  guard = a_ref->loadedData.LockRead();
        auto* loaded = *guard;
        if (loaded && loaded->data3D) {
            return loaded->data3D.get();
        }
        return nullptr;
    }

    RE::NiAVObject* Actor3D(RE::TESObjectREFR* a_ref)
    {
        if (!a_ref) {
            return nullptr;
        }
        __try {
            if (auto* node = GetActor3DRaw(a_ref); node && node->GetAsNiNode()) {
                return node;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }

        // Fallback: TESObjectREFR::loadedData (0xB8) -> LOADED_REF_DATA::data3D (0x08).
        __try {
            return GetLoaded3D(a_ref);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return nullptr;
    }

    RE::NiAVObject* Player3D()
    {
        return Actor3D(RE::PlayerCharacter::GetSingleton());
    }

    RE::NiAVObject* FindNode(RE::NiAVObject* a_root, std::string_view a_name)
    {
        if (!a_root || a_name.empty()) {
            return nullptr;
        }
        return a_root->GetObjectByName(RE::BSFixedString(a_name.data()));
    }
    // POD snapshot so the SEH block below never holds an object with a
    // destructor (MSVC C2712).
    struct NodeSnapshot
    {
        float         localT[3]{};
        float         localS{ 1.0f };
        float         worldT[3]{};
        float         worldS{ 1.0f };
        std::uint64_t flags{ 0 };
    };

    static bool ReadNodeSnapshot(const void* a_obj, NodeSnapshot& a_out)
    {
        __try {
            const auto* bytes = static_cast<const std::byte*>(a_obj);
            for (int i = 0; i < 3; ++i) {
                a_out.localT[i] = *reinterpret_cast<const float*>(bytes + 0x70 + i * 4);
                a_out.worldT[i] = *reinterpret_cast<const float*>(bytes + 0xB0 + i * 4);
            }
            a_out.localS = *reinterpret_cast<const float*>(bytes + 0x7C);
            a_out.worldS = *reinterpret_cast<const float*>(bytes + 0xBC);
            a_out.flags = *reinterpret_cast<const std::uint64_t*>(bytes + offsetof(RE::NiAVObject, flags));
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void LogNodeTransform(RE::NiAVObject* a_obj, const char* a_tag)
    {
        if (!a_obj) {
            VF_VLOG("probe {}: node missing", a_tag);
            return;
        }
        const auto* bytes = reinterpret_cast<const std::byte*>(static_cast<const void*>(a_obj));
        char        name[96]{};
        char        parentName[96]{};
        CopyFixedString(bytes + offsetof(RE::NiObjectNET, name), name, sizeof(name));
        std::uintptr_t parent = 0;
        ReadWord(a_obj, offsetof(RE::NiAVObject, parent), parent);
        if (parent && IsReadable(reinterpret_cast<const void*>(parent), 0x20)) {
            CopyFixedString(
                reinterpret_cast<const std::byte*>(reinterpret_cast<const void*>(parent)) +
                    offsetof(RE::NiObjectNET, name),
                parentName, sizeof(parentName));
        }
        NodeSnapshot snap;
        if (!ReadNodeSnapshot(a_obj, snap)) {
            VF_VLOG("probe {}: node {:p} unreadable", a_tag, static_cast<const void*>(a_obj));
            return;
        }
        // Matrix rows read directly: NiMatrix3 helpers live in the prebuilt
        // CommonLibSF and one of them resolves an address-library ID this game
        // build does not have, which aborts the plugin.
        const auto& m = a_obj->world.rotate;
        VF_VLOG("probe {}: '{}' {:p} class '{}' parent '{}' flags 0x{:X} local ({:.4f},{:.4f},{:.4f}) s={:.3f} world ({:.3f},{:.3f},{:.3f}) ws={:.3f} wrow [{:.3f},{:.3f},{:.3f}][{:.3f},{:.3f},{:.3f}][{:.3f},{:.3f},{:.3f}]",
            a_tag, name, static_cast<const void*>(a_obj), RttiName(a_obj), parentName, snap.flags,
            snap.localT[0], snap.localT[1], snap.localT[2], snap.localS,
            snap.worldT[0], snap.worldT[1], snap.worldT[2], snap.worldS,
            m.entry[0].x, m.entry[0].y, m.entry[0].z,
            m.entry[1].x, m.entry[1].y, m.entry[1].z,
            m.entry[2].x, m.entry[2].y, m.entry[2].z);
    }

    static bool NameLooksLikeWeapon(const char* a_name)
    {
        static constexpr const char* kHints[] = { "weapon", "weap", "holster", "gun", "rifle", "pistol",
            "pack", "boost" };
        if (!a_name || !*a_name) {
            return false;
        }
        for (const auto* hint : kHints) {
            for (const char* p = a_name; *p; ++p) {
                const char* a = p;
                const char* b = hint;
                while (*a && *b && ((*a | 0x20) == *b)) {
                    ++a;
                    ++b;
                }
                if (!*b) {
                    return true;
                }
            }
        }
        return false;
    }

    void LogSceneProbe(RE::NiAVObject* a_root)
    {
        if (!a_root) {
            return;
        }
        std::uintptr_t kids[96]{};
        const int      rootKids = ReadChildren(a_root, kids, 96);
        char           rootName[96]{};
        CopyFixedString(
            static_cast<const std::byte*>(static_cast<const void*>(a_root)) +
                offsetof(RE::NiObjectNET, name),
            rootName, sizeof(rootName));
        VF_VLOG("probe root '{}' {:p} class '{}' children {}", rootName,
            static_cast<const void*>(a_root), RttiName(a_root), rootKids);

        // Bone anchors the slots are parented to. The numbers show the scene's
        // unit system: legacy units would read tens, metres fractions.
        static constexpr const char* kBones[] = { "C_Hips", "C_Chest", "C_Spine2", "C_Spine1",
            "L_Thigh", "R_Thigh", "L_Calf", "R_Calf", "C_Neck1", "C_Head",
            "L_Foot", "L_Toe", "R_Foot", "R_Toe" };
        for (const auto* bone : kBones) {
            LogNodeTransform(FindNode(a_root, bone), bone);
        }

        // Anything the game itself attached for the equipped weapon.
        RE::NiAVObject* queue[192]{};
        int             depth[192]{};
        int             head = 0;
        int             tail = 0;
        queue[tail] = a_root;
        depth[tail] = 0;
        ++tail;
        int hits = 0;
        while (head < tail && hits < 12) {
            auto* node = queue[head];
            const int d = depth[head];
            ++head;
            if (!node || d >= 6) {
                continue;
            }
            const int n = ReadChildren(node, kids, 96);
            for (int i = 0; i < n && tail < 192; ++i) {
                auto* child = reinterpret_cast<RE::NiAVObject*>(kids[i]);
                if (!child) {
                    continue;
                }
                char childName[96]{};
                CopyFixedString(
                    static_cast<const std::byte*>(static_cast<const void*>(child)) +
                        offsetof(RE::NiObjectNET, name),
                    childName, sizeof(childName));
                if (NameLooksLikeWeapon(childName)) {
                    ++hits;
                    LogNodeTransform(child, childName);
                }
                queue[tail] = child;
                depth[tail] = d + 1;
                ++tail;
            }
        }
        VF_VLOG("probe: {} weapon-like node(s) in tree", hits);
    }

    // The game already assembled this weapon under the actor's 'Weapon' node.
    // Dump that subtree and check whether the model-DB part templates are the
    // very nodes used there - that decides if reparenting a template is safe.
    void LogEquippedWeaponProbe(RE::TESObjectREFR* a_ref, RE::TESObjectWEAP* a_weap,
                                RE::ExtraDataList* a_extra)
    {
        static std::uint32_t probedForms[3]{};
        static int           probeCount = 0;
        if (!a_ref || !a_weap || probeCount >= 3) {
            return;
        }
        const auto formID = a_weap->GetFormID();
        for (int i = 0; i < probeCount; ++i) {
            if (probedForms[i] == formID) {
                return;
            }
        }
        probedForms[probeCount++] = formID;

        auto* root       = Actor3D(a_ref);
        auto* weaponNode = root ? FindNode(root, "Weapon") : nullptr;
        VF_VLOG("probe equipped {:08X}: root {:p} weapon node {:p}", formID,
            static_cast<void*>(root), static_cast<void*>(weaponNode));
        if (!weaponNode) {
            return;
        }

        RE::NiAVObject* stack[64]{};
        int             depth[64]{};
        std::uintptr_t  tree[96]{};
        int             treeCount = 0;
        std::uintptr_t  kids[24]{};
        int             count = 1;
        int             lines = 0;
        stack[0] = weaponNode;
        while (count > 0 && lines < 32) {
            auto*     obj = stack[--count];
            const int d   = depth[count];
            ++lines;
            if (treeCount < 96) {
                tree[treeCount++] = reinterpret_cast<std::uintptr_t>(obj);
            }
            char          name[96]{};
            std::uint64_t refs  = 0;
            std::uint64_t flags = 0;
            float         tx = 0, ty = 0, tz = 0;
            CopyFixedString(
                static_cast<const std::byte*>(static_cast<const void*>(obj)) +
                    offsetof(RE::NiObjectNET, name),
                name, sizeof(name));
            ReadWord(obj, 0x08, refs);
            ReadWord(obj, offsetof(RE::NiAVObject, flags), flags);
            ReadFloat(obj, 0x70, tx);
            ReadFloat(obj, 0x74, ty);
            ReadFloat(obj, 0x78, tz);
            const int n = ReadChildren(obj, kids, 24);
            VF_VLOG("probe equipped {:08X}: d{} '{}' {:p} class '{}' refs {} flags 0x{:X} local ({:.3f},{:.3f},{:.3f}) kids {}",
                formID, d, name, static_cast<const void*>(obj), RttiName(obj), refs, flags,
                tx, ty, tz, n);
            if (d >= 4) {
                continue;
            }
            for (int i = n - 1; i >= 0 && count < 64; --i) {
                if (kids[i]) {
                    stack[count] = reinterpret_cast<RE::NiAVObject*>(kids[i]);
                    depth[count] = d + 1;
                    ++count;
                }
            }
        }

        std::vector<RE::BGSMod::Attachment::Mod*> mods;
        if (a_weap->embeddedWeaponMod) {
            CollectPartMods(a_weap->embeddedWeaponMod, mods, 0);
        }
        CollectInstanceMods(a_extra, formID, mods);
        int compared = 0;
        for (auto* mod : mods) {
            if (!mod || compared >= 6) {
                break;
            }
            char path[260]{};
            if (!CopyFixedString(&mod->model, path, sizeof(path)) || !LooksLikeNifPath(path)) {
                continue;
            }
            RE::NiPointer<RE::NiAVObject> part;
            int                           refs = 0;
            if (!LoadNif(path, part, nullptr, &refs)) {
                continue;
            }
            ++compared;
            const auto ptr = reinterpret_cast<std::uintptr_t>(part.get());
            bool       inTree = false;
            for (int i = 0; i < treeCount; ++i) {
                if (tree[i] == ptr) {
                    inTree = true;
                    break;
                }
            }
            std::uintptr_t parent = 0;
            ReadWord(part.get(), 0x120, parent);
            char parentName[96]{};
            if (parent) {
                CopyFixedString(
                    reinterpret_cast<const std::byte*>(parent) + offsetof(RE::NiObjectNET, name),
                    parentName, sizeof(parentName));
            }
            VF_VLOG("probe equipped {:08X}: part '{}' -> {:p} refs {} parent {:p} '{}' inTree {}",
                formID, path, static_cast<const void*>(part.get()), refs,
                reinterpret_cast<void*>(parent), parentName, inTree);
        }
    }

    static bool ContainsCI(const char* a_text, const char* a_needle)
    {
        if (!a_text || !a_needle || !*a_needle) {
            return false;
        }
        for (const char* p = a_text; *p; ++p) {
            const char* a = p;
            const char* b = a_needle;
            while (*a && *b && ((*a | 0x20) == *b)) {
                ++a;
                ++b;
            }
            if (!*b) {
                return true;
            }
        }
        return false;
    }

    // The ready/holster control is shared with reload ('WeaponReadyReload'),
    // so both devices expose the same event name; only the code type differs.
    static std::uint32_t FindReadyControlCode(RE::InputEvent::DeviceType a_device)
    {
        auto* control = RE::ControlMap::GetSingleton();
        if (!control) {
            return 0;
        }
        const auto mappings = control->GetMappings(
            RE::ControlMap::InputContextID::kMainGameplay, a_device);
        if (mappings.empty()) {
            return 0;
        }
        const auto usable = [](const RE::ControlMap::UserEventMapping& a_map) {
            return a_map.keyCode != 0 && a_map.keyCode != 0xFF;
        };
        const auto matches = [](const RE::ControlMap::UserEventMapping& a_map) {
            const char* id = a_map.eventID.c_str();
            return ContainsCI(id, "weapon") &&
                   (ContainsCI(id, "draw") || ContainsCI(id, "ready") || ContainsCI(id, "holster"));
        };
        std::uint32_t found = 0;
        for (const auto& map : mappings) {
            if (map.bindingSlot == RE::ControlMap::BindingSlot::kMain && matches(map) && usable(map)) {
                found = map.keyCode;
                break;
            }
        }
        if (!found) {
            for (const auto& map : mappings) {
                if (matches(map) && usable(map)) {
                    found = map.keyCode;
                    break;
                }
            }
        }
        return found;
    }

    std::uint32_t DrawWeaponKeyCode()
    {
        // GetMappings allocates and copies every keyboard mapping; PollDrawKey
        // asks for this 40 times a second, so the result is cached. A remap is
        // picked up by the next refresh.
        static std::uint32_t cached   = 0;
        static long long     cachedAt = 0;
        const long long      now      = NowMs();
        if (cached && now - cachedAt < 5000) {
            return cached;
        }
        const std::uint32_t found = FindReadyControlCode(RE::InputEvent::DeviceType::kKeyboard);
        static std::uint32_t loggedKey = 0;
        if (Slots::g_verboseLog && found != loggedKey) {
            loggedKey = found;
            if (auto* control = RE::ControlMap::GetSingleton()) {
                const auto mappings = control->GetMappings(
                    RE::ControlMap::InputContextID::kMainGameplay,
                    RE::InputEvent::DeviceType::kKeyboard);
                for (const auto& map : mappings) {
                    if (ContainsCI(map.eventID.c_str(), "weap")) {
                        VF_VLOG("draw key: mapping '{}' key 0x{:X} slot {} bound {}",
                            map.eventID.c_str(), map.keyCode, static_cast<int>(map.bindingSlot),
                            map.keyCode != 0 && map.keyCode != 0xFF);
                    }
                }
            }
            VF_VLOG("draw key: using 0x{:X}", found);
        }
        cached   = found;
        cachedAt = now;
        return found;
    }

    std::uint32_t DrawWeaponPadMask()
    {
        static std::uint32_t cached   = 0;
        static long long     cachedAt = 0;
        const long long      now      = NowMs();
        if (cached && now - cachedAt < 5000) {
            return cached;
        }
        cached   = FindReadyControlCode(RE::InputEvent::DeviceType::kGamepad);
        cachedAt = now;
        return cached;
    }

    // GetObjectByName walks the whole subtree, and a grafted OMOD model can
    // itself have a root named 'Weapon' (many gun NIFs do). Searching the
    // actor tree that way finds our own display part instead of the hand
    // node, so the skeleton's 'Weapon' bone has to be found while skipping
    // the display subtrees.
    static RE::NiAVObject* FindActorWeaponNode(RE::NiAVObject* a_root)
    {
        if (!a_root) {
            return nullptr;
        }
        RE::NiAVObject* queue[1024]{};
        int             head = 0;
        int             tail = 0;
        queue[tail++] = a_root;
        while (head < tail) {
            auto* obj = queue[head++];
            char  name[64]{};
            CopyFixedString(
                reinterpret_cast<const std::byte*>(static_cast<const void*>(obj)) +
                    offsetof(RE::NiObjectNET, name),
                name, sizeof(name));
            if (std::strncmp(name, "HG_Slot", 7) == 0) {
                continue;
            }
            if (_stricmp(name, "Weapon") == 0) {
                return obj;
            }
            std::uintptr_t kids[32]{};
            const int      n = ReadChildren(obj, kids, 32);
            for (int i = 0; i < n && tail < 1024; ++i) {
                queue[tail++] = reinterpret_cast<RE::NiAVObject*>(kids[i]);
            }
        }
        return nullptr;
    }

    static void NodeNameInto(const RE::NiAVObject* a_obj, char* a_out, std::size_t a_cap)
    {
        CopyFixedString(
            reinterpret_cast<const std::byte*>(static_cast<const void*>(a_obj)) +
                offsetof(RE::NiObjectNET, name),
            a_out, a_cap);
    }

    // a_obj sits at or below a_ancestor in the scene graph.
    static bool InSubtree(RE::NiAVObject* a_obj, RE::NiAVObject* a_ancestor)
    {
        for (auto* cur = a_obj; cur; cur = reinterpret_cast<RE::NiAVObject*>(cur->parent)) {
            if (cur == a_ancestor) {
                return true;
            }
        }
        return false;
    }

    // The hands carry two mounts directly on the chest bone: 'Weapon' (owns the
    // hand IK helpers) and 'WeaponLeft' (where one-handed weapons, pistols and
    // melee, are grafted). Any other node named 'Weapon'/'WeaponLeft' is the
    // engine's holstered display, e.g. the staging 'Weapon' node under 'Root'.
    static std::vector<RE::NiAVObject*> FindHandMounts(RE::NiAVObject* a_root)
    {
        std::vector<RE::NiAVObject*> out;
        if (!a_root) {
            return out;
        }
        std::vector<RE::NiAVObject*> queue{ a_root };
        for (std::size_t head = 0; head < queue.size(); ++head) {
            auto* obj = queue[head];
            char  name[96]{};
            NodeNameInto(obj, name, sizeof(name));
            if (std::strncmp(name, "HG_Slot", 7) == 0) {
                continue;
            }
            if (_stricmp(name, "Weapon") == 0 || _stricmp(name, "WeaponLeft") == 0) {
                char parentName[96]{};
                if (obj->parent) {
                    NodeNameInto(reinterpret_cast<const RE::NiAVObject*>(obj->parent), parentName,
                        sizeof(parentName));
                }
                if (_stricmp(parentName, "C_Chest") == 0) {
                    out.push_back(obj);
                }
            }
            std::uintptr_t kids[32]{};
            const int      n = ReadChildren(obj, kids, 32);
            for (int i = 0; i < n; ++i) {
                if (kids[i]) {
                    queue.push_back(reinterpret_cast<RE::NiAVObject*>(kids[i]));
                }
            }
        }
        return out;
    }

    bool HeldWeaponModelPresent(bool a_fresh)
    {
        // While the weapon is holstered the engine keeps only the hand IK
        // helpers under the actor's 'Weapon' node; the held model is attached
        // there when the weapon is drawn. The engine may leave a hidden model
        // parked there between draws, so only shown children count.
        // The actor tree walk is repeated by Tick and by every visibility
        // update, so a short cache keeps that off the frame. It must stay well
        // under the 150 ms tick or a draw is noticed a beat too late; callers
        // that are about to parent a shared template ask for a_fresh instead.
        static bool      cached   = false;
        static long long cachedAt = 0;
        const long long  now      = NowMs();
        if (!a_fresh && now - cachedAt < 60) {
            return cached;
        }
        cachedAt = now;
        auto* root = Player3D();
        const auto mounts = FindHandMounts(root);
        if (mounts.empty()) {
            static bool loggedMissing = false;
            if (Slots::g_verboseLog && !loggedMissing) {
                loggedMissing = true;
                VF_VLOG("held weapon: hand mounts not found");
            }
            cached = false;
            return false;
        }
        int         extra  = 0;
        int         ikChainCount = 0;
        int         inHand = 0;
        // The IK helpers mark where the hands actually are. A model parked on
        // the back sits under the same mount but far from them, so the world
        // distance separates a held weapon from the engine's parked copy.
        std::vector<RE::NiPoint3> ikWorlds;
        // Tighter than before: a holstered copy parked on the suit sat close
        // enough to the IK nodes to read as "in hand", which kept the weapon's
        // own slot hidden after it was sheathed. A genuinely held weapon has
        // its receiver within a hand's width.
        constexpr float           kInHandRadius = 0.4f;
        for (auto* mount : mounts) {
            std::uintptr_t ikKids[32]{};
            const int      ikCount = ReadChildren(mount, ikKids, 32);
            for (int i = 0; i < ikCount; ++i) {
                if (!ikKids[i]) {
                    continue;
                }
                auto* ikKid = reinterpret_cast<RE::NiAVObject*>(ikKids[i]);
                char  ikName[96]{};
                NodeNameInto(ikKid, ikName, sizeof(ikName));
                if (ContainsCI(ikName, "handik")) {
                    // A zero world means the transforms have not been
                    // computed yet (fresh tree after a camera swap); using it
                    // would place every part "far from the hands".
                    const auto p = ikKid->world.translate;
                    if (p.x * p.x + p.y * p.y + p.z * p.z > 0.0001f) {
                        ikWorlds.push_back(p);
                    }
                }
            }
        }
        for (auto* mount : mounts) {
            // A rifle hangs directly on the mount, but the engine grafts a
            // drawn one-handed weapon (pistol, blade) below the hand IK
            // helpers, so the whole branch under the mount is scanned.
            std::vector<std::pair<RE::NiAVObject*, int>> stack;
            std::uintptr_t kids[32]{};
            const int      count = ReadChildren(mount, kids, 32);
            for (int i = 0; i < count; ++i) {
                if (kids[i]) {
                    stack.emplace_back(reinterpret_cast<RE::NiAVObject*>(kids[i]), 1);
                }
            }
            int walked = 0;
            while (!stack.empty() && walked < 256) {
                const auto [obj, depth] = stack.back();
                stack.pop_back();
                ++walked;
                char name[96]{};
                NodeNameInto(obj, name, sizeof(name));
                if (std::strncmp(name, "HG_Slot", 7) == 0) {
                    continue;
                }
                const auto* bytes = reinterpret_cast<const std::byte*>(obj);
                const auto  flags = *reinterpret_cast<const std::uint64_t*>(bytes + offsetof(RE::NiAVObject, flags));
                const auto  scale = *reinterpret_cast<const float*>(bytes + 0x7C);
                // The IK helpers and a nested mount are not the model itself.
                if (!ContainsCI(name, "handik") && _stricmp(name, "Weapon") != 0 &&
                    _stricmp(name, "WeaponLeft") != 0 && (flags & 1) == 0 && scale > 0.001f) {
                    ++extra;
                    bool  nearHand = ikWorlds.empty();
                    float nearest  = 1e9f;
                    for (const auto& ik : ikWorlds) {
                        const auto dx = obj->world.translate.x - ik.x;
                        const auto dy = obj->world.translate.y - ik.y;
                        const auto dz = obj->world.translate.z - ik.z;
                        const auto d2 = dx * dx + dy * dy + dz * dz;
                        if (d2 < nearest) {
                            nearest = d2;
                        }
                        if (d2 < kInHandRadius * kInHandRadius) {
                            nearHand = true;
                        }
                    }
                    // A held pistol hangs below a hand IK helper; a rifle sits
                    // right on the mount, a hand's width from the helper. A
                    // sheathed copy parked elsewhere may still pass the radius
                    // test, so require one of these two shapes.
                    bool ikChain = false;
                    for (auto* p = reinterpret_cast<const RE::NiAVObject*>(obj->parent); p;
                         p = reinterpret_cast<const RE::NiAVObject*>(p->parent)) {
                        char pn[96]{};
                        NodeNameInto(p, pn, sizeof(pn));
                        if (ContainsCI(pn, "handik")) {
                            ikChain = true;
                            break;
                        }
                        if (_stricmp(pn, "C_Chest") == 0) {
                            break;
                        }
                    }
                    if ((ikChain && nearHand) || nearest < 0.0225f) {
                        ++inHand;
                    }
                    if (ikChain && nearHand) {
                        ++ikChainCount;
                    }
                }
                std::uintptr_t sub[32]{};
                const int      n = ReadChildren(obj, sub, 32);
                for (int i = 0; i < n; ++i) {
                    if (sub[i]) {
                        stack.emplace_back(reinterpret_cast<RE::NiAVObject*>(sub[i]), depth + 1);
                    }
                }
            }
        }
        static bool          loggedState = false;
        // One-handed weapons (pistols, blades) hang below the hand IK helpers
        // when held; the engine parks a sheathed one on the suit instead, off
        // that chain. Large weapons (rifles, heavies) sit right on the mount,
        // so they qualify when most of a big subtree is near the hands. A
        // small self-contained model counts only when every node is near.
        // Parked fragments (a few strays by the thigh) match none of these,
        // which is what kept the drawn flag pinned after sheathing.
        const bool           raw = (ikChainCount > 0) || (extra > 0 && inHand == extra) ||
                        (extra >= 20 && inHand * 2 >= extra) || (ikWorlds.empty() && extra > 0);
        // During a draw/sheathe the nodes hop between mounts for a frame or
        // two; flipping the state with them made the same slot hide and show
        // in a loop. A state has to hold for a moment before it is accepted.
        static bool      present   = false;
        static bool      rawSeen   = false;
        static long long rawSince  = 0;
        if (raw != rawSeen) {
            rawSeen  = raw;
            rawSince = now;
        } else if (raw != present && now - rawSince >= 250) {
            present = raw;
        }
        if (Slots::g_verboseLog && present != loggedState) {
            loggedState = present;
            VF_VLOG("held weapon: model {} ({} shown node(s), {} near the hands)",
                present ? "present" : "absent", extra, inHand);
        }
        cached = present;
        return present;
    }

    void LogShownWeaponGeometry()
    {
        auto* root = Player3D();
        if (!root || !Slots::g_verboseLog) {
            return;
        }
        struct Item
        {
            RE::NiAVObject* obj;
            int             depth;
            bool            weaponish;
        };
        Item           stack[2048];
        int            count = 1;
        stack[0]             = { root, 0, false };
        int shown = 0;
        while (count > 0) {
            const auto item = stack[--count];
            char       name[96]{};
            NodeNameInto(item.obj, name, sizeof(name));
            if (std::strncmp(name, "HG_Slot", 7) == 0) {
                continue;
            }
            const bool weaponish = item.weaponish || ContainsCI(name, "receiver") ||
                                   ContainsCI(name, "bullpup") || ContainsCI(name, "holster") ||
                                   ContainsCI(name, "weapon");
            const char* type = RttiName(item.obj);
            if (weaponish && type && std::strstr(type, "Geometry") &&
                (item.obj->flags & 1) == 0 && shown < 12) {
                std::string chain;
                for (auto* p = item.obj->parent; p; p = p->parent) {
                    char pn[96]{};
                    NodeNameInto(reinterpret_cast<const RE::NiAVObject*>(p), pn, sizeof(pn));
                    chain += pn;
                    if (auto* pp = p->parent) {
                        chain += '<';
                        if (chain.size() > 220) {
                            break;
                        }
                    } else {
                        break;
                    }
                }
                VF_VLOG("shown weapon: '{}' (d{}) flags 0x{:X} chain {}", name, item.depth,
                    item.obj->flags, chain);
                ++shown;
            }
            std::uintptr_t kids[32]{};
            const int      n = ReadChildren(item.obj, kids, 32);
            for (int i = 0; i < n && count < 2048; ++i) {
                if (kids[i]) {
                    stack[count++] = { reinterpret_cast<RE::NiAVObject*>(kids[i]), item.depth + 1, weaponish };
                }
            }
        }
        if (shown) {
            VF_VLOG("shown weapon: {} node(s) visible outside the slot clones", shown);
        }
    }

    // Diagnostic for the display assembly: the engine's own drawn weapon has
    // its OMOD parts placed correctly, so dump that tree once per draw. The
    // part hierarchy, local transforms and scales are what a display has to
    // reproduce when it grafts the same part models.
    // Depth-limited walk with the full local transform of every node. Used on
    // the engine's assembled clone and on the held weapon so the two socket
    // hierarchies can be compared node by node.
    static void DumpWeaponTree(RE::NiAVObject* a_root, std::uint32_t a_formID, const char* a_tag,
        int a_maxDepth, int a_maxNodes)
    {
        if (!a_root) {
            return;
        }
        struct Item
        {
            RE::NiAVObject* obj;
            int             depth;
        };
        Item stack[256];
        int  count = 1;
        stack[0] = { a_root, 0 };
        int logged = 0;
        while (count > 0 && logged < a_maxNodes) {
            const auto item = stack[--count];
            ++logged;
            const std::string tag = std::format("{} {:08X} d{}", a_tag, a_formID, item.depth);
            LogNodeTransform(item.obj, tag.c_str());
            if (item.depth >= a_maxDepth) {
                continue;
            }
            std::uintptr_t kids[32]{};
            const int      n = ReadChildren(item.obj, kids, 32);
            for (int i = n - 1; i >= 0 && count < 256; --i) {
                if (kids[i]) {
                    stack[count++] = { reinterpret_cast<RE::NiAVObject*>(kids[i]), item.depth + 1 };
                }
            }
        }
        VF_VLOG("weapon {:08X}: {} tree {} node(s)", a_formID, a_tag, logged);
    }

    void LoadPlacements()
    {
        std::ifstream f(PlacementCachePath(), std::ios::binary);
        if (!f.is_open()) {
            VF_VLOG("placements: no cache yet ({})", PlacementCachePath().string());
            return;
        }
        std::lock_guard lock(g_placementMutex);
        std::uint32_t   formID      = 0;
        std::uint64_t   sectionHash = 0;
        std::string     line;
        int             entries = 0;
        std::vector<std::pair<std::string, std::string>> pending;
        // A section is committed at the next header: the hash comes either on
        // the '[form:hash]' line or, for caches written by older builds, from
        // a legacy 'Hash=' key in the same section.
        const auto commit = [&] {
            if (!formID || pending.empty()) {
                pending.clear();
                return;
            }
            std::uint64_t hash = sectionHash;
            for (const auto& [key, value] : pending) {
                if (hash) {
                    break;
                }
                if (key == "Hash") {
                    hash = std::strtoull(value.c_str(), nullptr, 10);
                }
            }
            if (!hash) {
                pending.clear();
                return;
            }
            auto& config = g_placements[formID][hash];
            for (const auto& [key, value] : pending) {
                if (key == "Hash") {
                    continue;
                }
                float v[13]{};
                int   n = 0;
                const char* p = value.c_str();
                while (n < 13) {
                    char*       end = nullptr;
                    const float fv  = std::strtof(p, &end);
                    if (end == p) {
                        break;
                    }
                    v[n++] = fv;
                    p      = end;
                    if (*p != ',') {
                        break;
                    }
                    ++p;
                }
                if (n < 13) {
                    continue;
                }
                auto& x            = config.bySuffix[key];
                x.rotate.entry[0]  = RE::NiPoint4{ v[0], v[1], v[2], 0.0f };
                x.rotate.entry[1]  = RE::NiPoint4{ v[3], v[4], v[5], 0.0f };
                x.rotate.entry[2]  = RE::NiPoint4{ v[6], v[7], v[8], 0.0f };
                x.translate        = RE::NiPoint3{ v[9], v[10], v[11] };
                x.scale            = v[12];
                ++entries;
            }
            pending.clear();
        };
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty() || line[0] == ';') {
                continue;
            }
            if (line[0] == '[') {
                commit();
                char*       end = nullptr;
                const char* p   = line.c_str() + 1;
                formID          = static_cast<std::uint32_t>(std::strtoul(p, &end, 16));
                sectionHash     = (end && *end == ':') ? std::strtoull(end + 1, nullptr, 10) : 0;
                continue;
            }
            const auto eq = line.find('=');
            if (eq == std::string::npos) {
                continue;
            }
            pending.emplace_back(line.substr(0, eq), line.substr(eq + 1));
        }
        commit();
        int weapons = 0;
        for (auto& [id, configs] : g_placements) {
            for (auto& [hash, config] : configs) {
                if (!config.bySuffix.empty()) {
                    config.revision = ++g_placementSerial;
                    ++weapons;
                }
            }
        }
        logger::info("placements: restored {} part socket(s) for {} weapon configuration(s)",
            entries, weapons);
    }

    std::uint32_t PlacementRevision(std::uint32_t a_formID)
    {
        std::lock_guard lock(g_placementMutex);
        const auto      it = g_placements.find(a_formID);
        if (it == g_placements.end()) {
            return 0;
        }
        std::uint32_t revision = 0;
        for (const auto& [hash, cfg] : it->second) {
            revision = std::max(revision, cfg.revision);
        }
        return revision;
    }

    static RE::NiAVObject* FindNodeNoCase(RE::NiAVObject* a_root, std::string_view a_name)
    {
        if (!a_root) {
            return nullptr;
        }
        RE::NiAVObject* stack[256]{};
        int             count = 1;
        stack[0] = a_root;
        while (count > 0) {
            auto* obj = stack[--count];
            if (EqualsNoCase(NodeNameOf(obj), a_name)) {
                return obj;
            }
            std::uintptr_t kids[32]{};
            const int      n = ReadChildren(obj, kids, 32);
            for (int i = 0; i < n && count < 256; ++i) {
                if (kids[i]) {
                    stack[count++] = reinterpret_cast<RE::NiAVObject*>(kids[i]);
                }
            }
        }
        return nullptr;
    }

    // The actor root can hold more than one rig carrying the same bone names
    // (the camera keeps its own). Searching from the root returns whichever
    // comes first, so a display grafted that way can follow the view. Resolve
    // the bone in the subtree that also owns the 'Weapon' node instead.
    RE::NiAVObject* FindSkeletonNode(RE::NiAVObject* a_root, std::string_view a_name)
    {
        if (!a_root || a_name.empty()) {
            return nullptr;
        }
        auto* weapon = FindActorWeaponNode(a_root);
        if (!weapon) {
            return FindNode(a_root, a_name);
        }
        RE::NiAVObject* top = weapon;
        while (top->parent && reinterpret_cast<RE::NiAVObject*>(top->parent) != a_root) {
            top = reinterpret_cast<RE::NiAVObject*>(top->parent);
        }
        if (top == weapon) {
            return FindNode(a_root, a_name);
        }
        if (auto* bone = FindNodeNoCase(top, a_name)) {
            return bone;
        }
        return FindNode(a_root, a_name);
    }

    int CollectChildPtrs(RE::NiAVObject* a_obj, std::uintptr_t* a_out, int a_max)
    {
        __try {
            if (!a_obj || !a_out || a_max <= 0) {
                return 0;
            }
            return ReadChildren(a_obj, a_out, a_max);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    bool GetNodeName(RE::NiAVObject* a_obj, char* a_out, std::size_t a_cap)
    {
        __try {
            if (!a_obj || !a_out || a_cap < 2) {
                return false;
            }
            NodeNameInto(a_obj, a_out, a_cap);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool ObjectInTree(RE::NiAVObject* a_root, RE::NiAVObject* a_node)
    {
        __try {
            auto* cur = a_node;
            for (int i = 0; i < 96 && cur; ++i) {
                if (cur == a_root) {
                    return true;
                }
                cur = reinterpret_cast<RE::NiAVObject*>(cur->parent);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return false;
    }

    bool SkeletonReady()
    {
        auto* root = Player3D();
        return root && FindActorWeaponNode(root) && FindSkeletonNode(root, "C_Hips") &&
               FindSkeletonNode(root, "C_Chest");
    }

    bool GetWorldTransform(RE::NiAVObject* a_obj, RE::NiTransform& a_out)
    {
        __try {
            if (!a_obj) {
                return false;
            }
            a_out = a_obj->world;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool GetLocalTransform(RE::NiAVObject* a_obj, RE::NiTransform& a_out)
    {
        __try {
            if (!a_obj) {
                return false;
            }
            a_out = a_obj->local;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool SetLocalTransform(RE::NiAVObject* a_obj, const RE::NiTransform& a_local)
    {
        __try {
            if (!a_obj) {
                return false;
            }
            a_obj->local = a_local;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // The sheathed weapon of a spacesuit wearer is parked under the backpack
    // holster as a fully assembled copy, sockets included.
    static RE::NiAVObject* FindHolsteredReceiver(RE::NiAVObject* a_root)
    {
        struct Item
        {
            RE::NiAVObject* obj;
            bool            holster;
        };
        Item           stack[1024];
        int            count = 1;
        stack[0]             = { a_root, false };
        while (count > 0) {
            const auto item = stack[--count];
            if (!item.obj) {
                continue;
            }
            char name[96]{};
            NodeNameInto(item.obj, name, sizeof(name));
            if (std::strncmp(name, "HG_Slot", 7) == 0) {
                continue;
            }
            const bool holster = item.holster || ContainsCI(name, "backpackholster") ||
                                 ContainsCI(name, "backpack_holster");
            if (holster && _stricmp(name, "P-Receiver") == 0) {
                return item.obj;
            }
            std::uintptr_t kids[32]{};
            const int      n = ReadChildren(item.obj, kids, 32);
            for (int i = 0; i < n && count < 1024; ++i) {
                if (kids[i]) {
                    stack[count++] = { reinterpret_cast<RE::NiAVObject*>(kids[i]), holster };
                }
            }
        }
        return nullptr;
    }

    // Records where the engine mounted every OMOD part on the drawn weapon,
    // relative to the receiver. The display graft replays exactly this, which
    // is the only way to reproduce the connect-point transforms without
    // decoding the NIF extras.
    bool CaptureHeldPlacements(std::uint32_t a_formID)
    {
        if (!a_formID) {
            a_formID = EquippedWeaponFormID();
        }
        if (!a_formID) {
            // The draw transition can fire before the inventory reconcile has
            // published the equipped form; storing sockets under key 0 would
            // poison every later lookup.
            VF_VLOG("held weapon: equipped form unknown; sockets not learned");
            return false;
        }
        auto* weaponNode = FindActorWeaponNode(Player3D());
        auto* receiver   = weaponNode ? FindNodeNoCase(weaponNode, "P-Receiver") : nullptr;
        if (!receiver) {
            // A sheathed weapon with a spacesuit keeps an assembled copy under
            // the backpack holster. It carries the same P-* sockets, so the
            // placements can be learned from there without ever drawing it.
            if (auto* root = Player3D()) {
                receiver = FindHolsteredReceiver(root);
            }
        }
        if (!receiver) {
            VF_VLOG("held weapon {:08X}: no P-Receiver in the drawn or holstered tree; sockets not learned",
                a_formID);
            return false;
        }
        if (Slots::g_verboseLog) {
            // Placements are captured relative to this node, so its own local
            // transform has to be identity for them to apply under the stub.
            LogNodeTransform(receiver, "held receiver");
        }
        std::unordered_map<std::string, RE::NiTransform> found;
        struct Item
        {
            RE::NiAVObject* obj;
            RE::NiTransform xform;
        };
        Item           stack[256];
        int            count = 0;
        std::uintptr_t kids[32]{};
        const auto     pushChildren = [&](RE::NiAVObject* a_parent, const RE::NiTransform& a_xform) {
            const int n = ReadChildren(a_parent, kids, 32);
            for (int i = n - 1; i >= 0 && count < 256; --i) {
                if (!kids[i]) {
                    continue;
                }
                auto* child = reinterpret_cast<RE::NiAVObject*>(kids[i]);
                stack[count].obj = child;
                stack[count].xform = ComposeChildThenParent(child->local, a_xform);
                ++count;
            }
        };
        // The receiver's children are the first level of the assembly.
        const int n = ReadChildren(receiver, kids, 32);
        for (int i = n - 1; i >= 0 && count < 256; --i) {
            if (!kids[i]) {
                continue;
            }
            auto* child = reinterpret_cast<RE::NiAVObject*>(kids[i]);
            stack[count].obj = child;
            stack[count].xform = child->local;
            ++count;
        }
        while (count > 0) {
            const auto  item = stack[--count];
            const std::string name = NodeNameOf(item.obj);
            if (StartsWithNoCase(name, "P-") && name.size() > 2) {
                found[ToLower(name.substr(2))] = item.xform;
            }
            pushChildren(item.obj, item.xform);
        }
        if (found.empty()) {
            return false;
        }
        // The sockets belong to the mod configuration currently in hand, so
        // the hash comes from the equipped inventory instance. Two instances
        // of the same weapon can differ; an ambiguous match must not poison
        // either configuration's cache entry.
        std::uint64_t partHash = 0;
        if (auto* player = RE::PlayerCharacter::GetSingleton()) {
            std::vector<InventoryEntry> items;
            ReadInventory(player, items);
            std::uint64_t lastHash = 0;
            int           matches  = 0;
            for (const auto& item : items) {
                if (!item.object || item.object->GetFormID() != a_formID) {
                    continue;
                }
                ++matches;
                lastHash = WeaponPartHash(item.object, item.extra);
                if (item.equipped) {
                    partHash = lastHash;
                    break;
                }
            }
            if (!partHash && matches == 1) {
                partHash = lastHash;
            }
        }
        if (!partHash) {
            // Without a configuration hash the sockets could never be matched
            // to an instance, so keep them out of the cache.
            VF_VLOG("held weapon {:08X}: mod configuration ambiguous; sockets not cached", a_formID);
            return false;
        }
        bool changed   = false;
        bool repersist = false;
        {
            std::lock_guard lock(g_placementMutex);
            auto&           weapon = g_placements[a_formID][partHash];
            changed = weapon.bySuffix.size() != found.size();
            if (!changed) {
                for (const auto& [suffix, xform] : found) {
                    const auto it = weapon.bySuffix.find(suffix);
                    if (it == weapon.bySuffix.end() ||
                        std::memcmp(&it->second, &xform, sizeof(xform)) != 0) {
                        changed = true;
                        break;
                    }
                }
            }
            repersist       = changed;
            weapon.bySuffix = std::move(found);
            if (changed || weapon.revision == 0) {
                weapon.revision = ++g_placementSerial;
            }
            VF_VLOG("held weapon {:08X}: learned {} part socket(s) for mod set {}, revision {} ({}change)",
                a_formID, weapon.bySuffix.size(), partHash, weapon.revision, changed ? "" : "no ");
            if (repersist) {
                WritePlacementCacheLocked();
            }
        }
        return changed;
    }

    void ProbeHeldWeaponTree(std::uint32_t a_formID)
    {
        if (!a_formID) {
            a_formID = EquippedWeaponFormID();
        }
        CaptureHeldPlacements(a_formID);
        auto* weaponNode = FindActorWeaponNode(Player3D());
        if (!weaponNode) {
            VF_VLOG("held weapon {:08X}: 'Weapon' node missing; no tree to probe", a_formID);
            return;
        }
        if (Slots::g_verboseLog) {
            DumpWeaponTree(weaponNode, a_formID, "held", 5, 160);
        }
    }

    bool PartModelsAvailable(const std::vector<std::string>& a_paths)
    {
        for (const auto& path : a_paths) {
            RE::NiPointer<RE::NiAVObject> probe;
            int                           refs = 0;
            if (!LoadNif(path.c_str(), probe, nullptr, &refs)) {
                continue;
            }
            auto* node = probe->GetAsNiNode();
            if (node && !node->parent) {
                return true;
            }
        }
        return false;
    }

    static void Clone3DRaw(RE::TESBoundObject* a_object, RE::NiPointer<RE::NiAVObject>* a_out)
    {
        // A null requester yields the item's world model. An actor requester
        // returns that actor's own rig, never an item, so it is not offered.
        a_object->Clone3D(nullptr, *a_out);
    }

    bool CloneModel(RE::TESBoundObject* a_object, RE::NiPointer<RE::NiAVObject>& a_out)
    {
        a_out.reset();
        if (!a_object) {
            return false;
        }
        static bool loggedCloneFn = false;
        if (!loggedCloneFn) {
            loggedCloneFn = true;
            auto**     vtable = *reinterpret_cast<void***>(a_object);
            const auto fn     = reinterpret_cast<std::uintptr_t>(vtable ? vtable[0x78] : nullptr);
            VF_VLOG("probe Clone3D: vtable {:p} slot 0x78 {:p} (RVA 0x{:X})",
                static_cast<void*>(vtable), reinterpret_cast<void*>(fn),
                fn > ModuleBase() ? fn - ModuleBase() : 0);
        }
        __try {
            Clone3DRaw(a_object, &a_out);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            a_out.reset();
            return false;
        }
        return a_out != nullptr;
    }

    // A weapon the engine has already assembled (its world model) clones with
    // its OMOD parts mounted under the receiver's attach-point sockets, so the
    // subtree contains BSGeometry nodes. The Bullpup stub carries only empty
    // sockets and needs the OMOD graft. An assembled clone must never receive
    // grafted shared templates: those are the very nodes the engine mounts on
    // the held weapon, and re-parenting them leaves one of the two broken.
    static bool CloneHasGeometry(RE::NiAVObject* a_root)
    {
        if (!a_root) {
            return false;
        }
        struct Item
        {
            RE::NiAVObject* obj;
            int             depth;
        };
        Item stack[256];
        int  count = 1;
        stack[0] = { a_root, 0 };
        int visited = 0;
        while (count > 0 && visited < 512) {
            const auto item = stack[--count];
            ++visited;
            const char* type = RttiName(item.obj);
            if (type && std::strstr(type, "Geometry")) {
                return true;
            }
            if (item.depth >= 4) {
                continue;
            }
            std::uintptr_t kids[32]{};
            const int      n = ReadChildren(item.obj, kids, 32);
            for (int i = 0; i < n && count < 256; ++i) {
                if (kids[i]) {
                    stack[count++] = { reinterpret_cast<RE::NiAVObject*>(kids[i]), item.depth + 1 };
                }
            }
        }
        return false;
    }

    bool DisplayHasGeometry(RE::NiAVObject* a_root)
    {
        if (!a_root) {
            return false;
        }
        struct Item
        {
            RE::NiAVObject* obj;
            int             depth;
        };
        Item stack[512];
        int  count = 1;
        stack[0] = { a_root, 0 };
        int visited = 0;
        while (count > 0 && visited < 2048) {
            const auto item = stack[--count];
            ++visited;
            const char* type = RttiName(item.obj);
            if (type && std::strstr(type, "Geometry") && (item.obj->flags & 1) == 0) {
                return true;
            }
            if (item.depth >= 8) {
                continue;
            }
            std::uintptr_t kids[32]{};
            const int      n = ReadChildren(item.obj, kids, 32);
            for (int i = 0; i < n && count < 512; ++i) {
                if (kids[i]) {
                    stack[count++] = { reinterpret_cast<RE::NiAVObject*>(kids[i]), item.depth + 1 };
                }
            }
        }
        return false;
    }

    bool CloneModelEx(RE::TESBoundObject*            a_object,
                      RE::TBO_InstanceData*          a_instance,
                      RE::ExtraDataList*             a_extra,
                      RE::NiPointer<RE::NiAVObject>& a_out,
                      int*                           a_parts,
                      std::vector<RE::NiPointer<RE::NiAVObject>>* a_attachedParts,
                      bool*                          a_assembled,
                      int*                           a_failedParts,
                      std::vector<std::string>*      a_failedPaths,
                      int*                           a_busyParts)
    {
        if (a_parts) {
            *a_parts = 0;
        }
        if (a_busyParts) {
            *a_busyParts = 0;
        }
        if (a_assembled) {
            *a_assembled = false;
        }
        if (a_failedParts) {
            *a_failedParts = 0;
        }
        if (a_attachedParts) {
            a_attachedParts->clear();
        }
        if (a_failedPaths) {
            a_failedPaths->clear();
        }
        auto* weap = a_object ? a_object->As<RE::TESObjectWEAP>() : nullptr;
        if (!CloneModel(a_object, a_out)) {
            return false;
        }
        static int g_probedClones = 0;
        const bool deepProbe =
            Slots::g_verboseLog && a_object && g_probedClones < 2;
        if (weap) {
            const bool assembled = CloneHasGeometry(a_out.get());
            if (a_assembled) {
                *a_assembled = assembled;
            }
            if (deepProbe) {
                // Dump what the model DB handed back before any graft: the
                // socket hierarchy and every local transform are the reference
                // the display must reproduce.
                DumpWeaponTree(a_out.get(), a_object->GetFormID(), "clone-pre", 3, 90);
            }
            if (assembled) {
                VF_VLOG("weapon {:08X}: clone is pre-assembled; OMOD graft skipped", a_object->GetFormID());
            } else {
                const int failed = AttachWeaponParts(
                    weap, a_instance, a_extra, a_out.get(), a_parts, a_attachedParts, a_failedPaths,
                    a_busyParts);
                if (a_failedParts) {
                    *a_failedParts = failed;
                }
            }
        }
        if (Slots::g_verboseLog && a_object) {
            if (g_probedClones < 2) {
                LogNodeBrief(a_out.get(), a_object->GetFormID(), "clone");
                if (g_probedClones == 0) {
                    ProbeExtras(a_out.get(), a_object->GetFormID(), "clone");
                    LogPartTree(a_out.get(), a_object->GetFormID(), "clone");
                }
                ++g_probedClones;
            }
        }
        return true;
    }

    std::uint64_t WeaponPartHash(RE::TESBoundObject* a_object, RE::ExtraDataList* a_extra)
    {
        auto* a_weap = a_object ? a_object->As<RE::TESObjectWEAP>() : nullptr;
        if (!a_weap) {
            return 0;
        }
        std::vector<RE::BGSMod::Attachment::Mod*> mods;
        if (a_weap->embeddedWeaponMod) {
            CollectPartMods(a_weap->embeddedWeaponMod, mods, 0);
        }
        CollectInstanceMods(a_extra, a_weap->GetFormID(), mods);
        return HashModIDs(std::move(mods));
    }

    std::vector<std::string> WeaponPartPaths(RE::TESBoundObject* a_object, RE::ExtraDataList* a_extra)
    {
        std::vector<std::string> out;
        auto*                    a_weap = a_object ? a_object->As<RE::TESObjectWEAP>() : nullptr;
        if (!a_weap) {
            return out;
        }
        std::vector<RE::BGSMod::Attachment::Mod*> mods;
        if (a_weap->embeddedWeaponMod) {
            CollectPartMods(a_weap->embeddedWeaponMod, mods, 0);
        }
        CollectInstanceMods(a_extra, a_weap->GetFormID(), mods);
        for (auto* mod : mods) {
            char path[260]{};
            if (mod && CopyFixedString(&mod->model, path, sizeof(path)) && LooksLikeNifPath(path)) {
                out.emplace_back(path);
            }
        }
        return out;
    }

    const char* ModelPath(RE::TESForm* a_form)
    {
        if (!a_form) {
            return nullptr;
        }
        if (auto* weap = a_form->As<RE::TESObjectWEAP>()) {
            return weap->model.c_str();
        }
        if (auto* armo = a_form->As<RE::TESObjectARMO>()) {
            const char* path = armo->worldModels[RE::SEX::kMale].model.c_str();
            if (!path || !*path) {
                path = armo->worldModels[RE::SEX::kFemale].model.c_str();
            }
            return path;
        }
        if (auto* misc = a_form->As<RE::TESObjectMISC>()) {
            return misc->model.c_str();
        }
        return nullptr;
    }

    std::string DisplayName(RE::TESForm* a_form)
    {
        if (!a_form) {
            return {};
        }
        const auto tryName = [](const char* a_name) -> std::string {
            return a_name && *a_name ? a_name : std::string{};
        };
        if (auto* weap = a_form->As<RE::TESObjectWEAP>()) {
            if (auto name = tryName(weap->GetFullName()); !name.empty()) {
                return name;
            }
        } else if (auto* armo = a_form->As<RE::TESObjectARMO>()) {
            if (auto name = tryName(armo->GetFullName()); !name.empty()) {
                return name;
            }
        } else if (auto* misc = a_form->As<RE::TESObjectMISC>()) {
            if (auto name = tryName(misc->GetFullName()); !name.empty()) {
                return name;
            }
        }
        return {};
    }

    void ReadInventory(RE::TESObjectREFR* a_ref, std::vector<InventoryEntry>& a_out)
    {
        a_out.clear();
        if (!a_ref) {
            return;
        }
        auto guard = a_ref->inventoryList.LockRead();
        auto* inv = *guard;
        if (!inv) {
            return;
        }
        a_out.reserve(inv->data.size());
        for (auto& item : inv->data) {
            if (!item.object) {
                continue;
            }
            // Identical weapons assigned to different quick slots are separate
            // stacks of one inventory row, and each stack's ExtraDataList holds
            // its own quick-slot index. Emit one entry per stack so both
            // displays reach the reconcile.
            struct StackFav
            {
                int                index;
                RE::ExtraDataList* extra;
                std::uint32_t      count;
            };
            std::uint32_t      total = 0;
            RE::ExtraDataList* firstExtra = nullptr;
            StackFav           favs[8]{};
            int                favCount = 0;
            for (auto& stack : item.stacks) {
                total += stack.count;
                if (!stack.extra) {
                    continue;
                }
                if (!firstExtra) {
                    firstExtra = stack.extra.get();
                }
                auto* fav = stack.extra->GetByType(RE::ExtraDataType::kFavorite);
                if (!fav) {
                    continue;
                }
                const auto index = *reinterpret_cast<const std::int8_t*>(reinterpret_cast<const std::byte*>(fav) + 0x18);
                if (index < 0 || index >= Slots::FAV_SLOTS) {
                    continue;
                }
                bool merged = false;
                for (int i = 0; i < favCount; ++i) {
                    if (favs[i].index == index) {
                        favs[i].count += stack.count;
                        merged = true;
                        break;
                    }
                }
                if (!merged && favCount < 8) {
                    favs[favCount++] = { index, stack.extra.get(), stack.count };
                }
            }
            if (favCount > 1) {
                std::string wheels;
                for (int i = 0; i < favCount; ++i) {
                    if (!wheels.empty()) {
                        wheels += ',';
                    }
                    wheels += std::to_string(favs[i].index);
                }
                VF_VLOG("inventory {:08X}: {} stack(s) carry wheels [{}]", item.object->GetFormID(),
                    item.stacks.size(), wheels);
            }

            const bool equipped = item.IsEquipped();
            if (favCount == 0) {
                InventoryEntry entry;
                entry.object = item.object;
                entry.instanceData = item.instanceData.get();
                entry.extra = firstExtra;
                entry.count = total;
                entry.equipped = equipped;
                // Starfield caches the assigned quick slot on the inventory row.
                const int rowSlot = static_cast<int>(item.unk24);
                entry.favorite = rowSlot >= 0 && rowSlot < Slots::FAV_SLOTS ? rowSlot : -1;
                a_out.push_back(entry);
                continue;
            }
            for (int i = 0; i < favCount; ++i) {
                InventoryEntry entry;
                entry.object = item.object;
                entry.instanceData = item.instanceData.get();
                entry.extra = favs[i].extra;
                entry.count = favs[i].count;
                entry.equipped = equipped;
                entry.favorite = favs[i].index;
                a_out.push_back(entry);
            }
        }
    }

    std::uint32_t EquippedWeaponFormID()
    {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) {
            return 0;
        }
        std::vector<InventoryEntry> items;
        ReadInventory(player, items);
        for (const auto& item : items) {
            if (item.equipped && item.object && item.object->As<RE::TESObjectWEAP>()) {
                return item.object->GetFormID();
            }
        }
        return 0;
    }

    void Show(RE::NiAVObject* a_obj, bool a_on)
    {
        if (!a_obj) {
            return;
        }
        constexpr std::uint64_t kHidden = 1ull << 0;
        if (a_on) {
            a_obj->flags &= ~kHidden;
        } else {
            a_obj->flags |= kHidden;
        }
    }

    bool IsShown(RE::NiAVObject* a_obj)
    {
        if (!a_obj) {
            return false;
        }
        constexpr std::uint64_t kHidden = 1ull << 0;
        return (a_obj->flags & kHidden) == 0;
    }

    RE::NiMatrix3 EulerXYZ(float a_x, float a_y, float a_z)
    {
        const float sx = std::sin(a_x), cx = std::cos(a_x);
        const float sy = std::sin(a_y), cy = std::cos(a_y);
        const float sz = std::sin(a_z), cz = std::cos(a_z);

        RE::NiMatrix3 m;
        m[0] = RE::NiPoint4{ cy * cz, cy * sz, -sy, 0.0f };
        m[1] = RE::NiPoint4{ sx * sy * cz - cx * sz, sx * sy * sz + cx * cz, sx * cy, 0.0f };
        m[2] = RE::NiPoint4{ cx * sy * cz + sx * sz, cx * sy * sz - sx * cz, cx * cy, 0.0f };
        return m;
    }
}
