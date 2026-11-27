#pragma once

#include <algorithm>
#include <atomic>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <iterator>
#include <string>
#include <unistd.h>
#include <vector>

#include <utfcpp/checked.h>

#include "UE/UEGameProfile.hpp"
using namespace UEMemory;

// Object array discovery and in-process name resolution for AArch64 profiles.
class IGameProfileAndroid : public IGameProfile
{
public:
    bool ArchSupprted() const override
    {
        return GetUnrealELF().header().e_machine == EM_AARCH64;
    }

protected:
    uintptr_t GetGUObjectArrayPtr() const final
    {
        if (const uintptr_t address = FindGUObjectArrayViaFinishDestroy())
            return address;
        return FindGUObjectArrayByPattern();
    }

    virtual uintptr_t FindGUObjectArrayByPattern() const = 0;

    uintptr_t GetNamesPtr() const override
    {
        if (kMgr.processID() != getpid())
        {
            LOGE("This profile resolves names through the in-process FName::ToString overload");
            return 0;
        }

        _nameToString = FindFNameToString();
        if (!_nameToString) return 0;

        // InitUEVars requires a readable address even when ToString owns name lookup.
        return GetUnrealELF().base();
    }

    static uintptr_t DecodeBranchTarget(uint32_t insn, uintptr_t pc)
    {
        int32_t imm26 = insn & 0x03FFFFFF;
        if (imm26 & 0x02000000) imm26 |= (int32_t)0xFC000000;
        return pc + (int64_t)imm26 * 4;
    }

    // True when the profile's object array layout reads a sane object count and
    // a readable object 1 at address.
    bool IsObjectArray(uintptr_t address) const
    {
        if (!address) return false;
        const UE_Offsets *o = GetOffsets();
        const uintptr_t objObjects = address + o->FUObjectArray.ObjObjects;
        const int32_t count = vm_rpm_ptr<int32_t>((void *)(objObjects + o->TUObjectArray.NumElements));
        uintptr_t items = vm_rpm_ptr<uintptr_t>((void *)(objObjects + o->TUObjectArray.Objects));
        if (count <= 1 || count > 0x1000000 || !items) return false;
        if (o->TUObjectArray.NumElementsPerChunk) items = vm_rpm_ptr<uintptr_t>((void *)items);
        const uintptr_t object = vm_rpm_ptr<uintptr_t>((void *)(items + o->FUObjectItem.Size + o->FUObjectItem.Object));
        return object && IsPtrReadable(object);
    }

    uintptr_t FindAdrpXrefToAddr(uintptr_t target) const
    {
        if (!target) return 0;
        const uintptr_t targetPage = target & ~uintptr_t(0xFFF);

        const size_t kChunkInsns = 0x40000;
        std::vector<uint32_t> buf(kChunkInsns);

        for (auto &seg : GetUnrealELF().segments())
        {
            if (!seg.readable || !seg.is_private) continue;
            if (!isEmulator() && !seg.executable) continue;

            for (uintptr_t base = seg.startAddress; base < seg.endAddress; base += kChunkInsns * 4)
            {
                size_t remain = (seg.endAddress - base) / 4;
                size_t n = remain < kChunkInsns ? remain : kChunkInsns;
                if (!vm_rpm_ptr((void *)base, buf.data(), n * sizeof(uint32_t)))
                    continue;

                for (size_t i = 0; i < n; i++)
                {
                    uint32_t insn = buf[i];
                    if ((insn & 0x9F000000) != 0x90000000) continue;  // ADRP

                    int64_t imm = (int64_t)((((insn >> 5) & 0x7FFFF) << 2) | ((insn >> 29) & 0x3));
                    imm = (imm << 43) >> 43;
                    imm <<= 12;

                    uintptr_t pc = base + i * 4;
                    if (((pc & ~uintptr_t(0xFFF)) + (uintptr_t)imm) != targetPage) continue;
                    if (Arm64::DecodeADRL(pc) == target) return pc;
                }
            }
        }
        return 0;
    }

    // UGameEngine::FinishDestroy logs "Game engine shut down" and tail-calls
    // UObject::FinishDestroy, whose first global load is GUObjectArray.
    uintptr_t FindGUObjectArrayViaFinishDestroy() const
    {
        static const char *kPat =
            "47 00 61 00 6D 00 65 00 20 00 65 00 6E 00 67 00 69 00 6E 00 65 00 "
            "20 00 73 00 68 00 75 00 74 00 20 00 64 00 6F 00 77 00 6E 00 00 00";
        uintptr_t strAddr = findIdaPattern(PATTERN_MAP_TYPE::ANY_R, kPat, 0);
        if (!strAddr) { LOGE("FinishDestroy: \"Game engine shut down\" not found"); return 0; }

        uintptr_t xref = FindAdrpXrefToAddr(strAddr);
        if (!xref) { LOGE("FinishDestroy: no ADRP reference to %p", (void *)strAddr); return 0; }

        uintptr_t funcStart = 0;
        for (int i = 0; i < 0x100; i++)
        {
            uintptr_t p = xref - (uintptr_t)i * 4;
            if ((vm_rpm_ptr<uint32_t>((void *)p) & 0xFC407FFF) == 0xA8007BFD) { funcStart = p; break; }  // STP X29,X30,[SP,..]
        }
        if (!funcStart) { LOGE("FinishDestroy: no prologue above %p", (void *)xref); return 0; }

        // The super call is the far tail-call B, or the last BL before RET.
        uintptr_t target = 0;
        for (uintptr_t p = funcStart; p < funcStart + 0x200; p += 4)
        {
            uint32_t insn = vm_rpm_ptr<uint32_t>((void *)p);
            if (insn == 0xD65F03C0) break;  // RET
            if ((insn & 0xFC000000) == 0x14000000)
            {
                uintptr_t t = DecodeBranchTarget(insn, p);
                if (t < funcStart || t > funcStart + 0x400) { target = t; break; }
            }
            else if ((insn & 0xFC000000) == 0x94000000)
            {
                target = DecodeBranchTarget(insn, p);
            }
        }
        if (!target) { LOGE("FinishDestroy: no super call in %p", (void *)funcStart); return 0; }

        ElfScanner ue = GetUnrealELF();
        for (uintptr_t p = target; p < target + 0x80; p += 4)
        {
            uint32_t a = vm_rpm_ptr<uint32_t>((void *)p);
            if ((a & 0x9F000000) != 0x90000000) continue;  // ADRP
            uint32_t rd = a & 0x1F;
            int64_t imm = (int64_t)((((a >> 5) & 0x7FFFF) << 2) | ((a >> 29) & 0x3));
            imm = (imm << 43) >> 43;
            imm <<= 12;
            uintptr_t page = (p & ~uintptr_t(0xFFF)) + (uintptr_t)imm;
            for (uintptr_t q = p + 4; q < p + 0x20; q += 4)
            {
                uint32_t l = vm_rpm_ptr<uint32_t>((void *)q);
                if ((l & 0xFFC00000) == 0xF9400000 && ((l >> 5) & 0x1F) == rd)  // LDR Xt,[Xd,#imm12]
                {
                    uintptr_t arr = vm_rpm_ptr<uintptr_t>((void *)(page + (uintptr_t)((l >> 10) & 0xFFF) * 8));
                    if (arr >= ue.base() && arr < ue.end() && IsObjectArray(arr))
                    {
                        LOGI("FinishDestroy: GUObjectArray = <Base> + 0x%lX", (unsigned long)(arr - ue.base()));
                        return arr;
                    }
                }
            }
        }
        LOGE("FinishDestroy: no valid GUObjectArray in %p", (void *)target);
        return 0;
    }

    virtual bool IsFNamePassedByValue() const
    {
        return false;
    }

    // Profiles with a shared external and in-process decoder override this entry point.
    std::string GetNameByID(int32_t id) const override
    {
        if (id < 0 || !_nameToString || kMgr.processID() != getpid()) return {};

        // ToString indexes the name pool unchecked, and the prober passes ids read
        // from candidate offsets, so a fault inside it answers "not a name".
        static std::atomic<bool> installed{false};
        if (!installed.exchange(true))
        {
            struct sigaction sa{};
            sa.sa_sigaction = OnFault;
            sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
            sigemptyset(&sa.sa_mask);
            sigaction(SIGSEGV, &sa, &PreviousHandler(SIGSEGV));
            sigaction(SIGBUS, &sa, &PreviousHandler(SIGBUS));
        }
        char16_t buffer[kNameCapacity]{};
        if (sigsetjmp(FaultJump(), 1) != 0) return {};
        InCall() = true;
        int32_t length;
        if (IsFNamePassedByValue())
        {
            using ToString = int32_t (*)(uint64_t, char16_t *, uint32_t);
            length = reinterpret_cast<ToString>(_nameToString)(static_cast<uint32_t>(id), buffer, kNameCapacity);
        }
        else
        {
            struct FNameKey { int32_t Comparison; int32_t Number; } key{id, 0};
            using ToString = int32_t (*)(const FNameKey *, char16_t *, uint32_t);
            length = reinterpret_cast<ToString>(_nameToString)(&key, buffer, kNameCapacity);
        }
        InCall() = false;

        if (length <= 0 || length >= static_cast<int32_t>(kNameCapacity)) return {};
        const auto end = std::find(buffer, buffer + length, u'\0');
        std::string result;
        try
        {
            utf8::utf16to8(buffer, end, std::back_inserter(result));
        }
        catch (const utf8::invalid_utf16 &)
        {
            return {};
        }
        return result;
    }

private:
    // Short-name helpers pass NAME_SIZE + 1 + 10 UTF-16 units to the buffer overload.
    static constexpr uint32_t kNameCapacity = 1035;
    mutable uintptr_t _nameToString = 0;

    uintptr_t FindFNameToString() const
    {
        constexpr uint32_t kMovCapacity = 0x52800002u | (kNameCapacity << 5);  // MOV W2, #0x40B
        constexpr size_t kCallWindow = 8;
        constexpr size_t kChunkWords = 0x40000;
        struct Candidate
        {
            uintptr_t target;
            size_t votes;
            size_t minGap;
        };

        const auto ue = GetUnrealELF();
        const bool emulated = isEmulator();
        auto segments = ue.segments();
        std::erase_if(segments, [emulated](const auto &segment) {
            return !segment.readable || !segment.is_private || (!emulated && !segment.executable);
        });

        std::vector<Candidate> candidates;
        std::vector<uint32_t> instructions(kChunkWords + kCallWindow);
        for (const auto &segment : segments)
        {
            for (uintptr_t base = segment.startAddress; base < segment.endAddress;
                 base += kChunkWords * sizeof(uint32_t))
            {
                const auto remaining = (segment.endAddress - base) / sizeof(uint32_t);
                const auto anchors = std::min(kChunkWords, remaining);
                // Include lookahead across chunk boundaries without voting twice for an anchor.
                const auto words = std::min(kChunkWords + kCallWindow, remaining);
                if (words == 0 || !vm_rpm_ptr(reinterpret_cast<const void *>(base), instructions.data(),
                                              words * sizeof(uint32_t)))
                    continue;

                for (size_t i = 0; i < anchors; ++i)
                {
                    if (instructions[i] != kMovCapacity) continue;
                    const auto limit = std::min(i + kCallWindow + 1, words);
                    const auto isCall = [](uint32_t insn) { return (insn & 0xFC000000) == 0x94000000; };
                    const auto call = std::find_if(instructions.data() + i + 1, instructions.data() + limit, isCall);
                    if (call == instructions.data() + limit) continue;

                    const auto index = static_cast<size_t>(call - instructions.data());
                    const uintptr_t target = DecodeBranchTarget(*call, base + index * sizeof(uint32_t));
                    if (!std::any_of(segments.begin(), segments.end(), [target](const auto &range) {
                            return target >= range.startAddress && target < range.endAddress;
                        }))
                        continue;

                    const auto gap = index - i;
                    const auto candidate = std::find_if(candidates.begin(), candidates.end(), [target](const auto &item) {
                        return item.target == target;
                    });
                    if (candidate == candidates.end())
                        candidates.push_back({target, 1, gap});
                    else
                    {
                        ++candidate->votes;
                        candidate->minGap = std::min(candidate->minGap, gap);
                    }
                }
            }
        }

        const auto best = std::max_element(candidates.begin(), candidates.end(), [](const auto &left, const auto &right) {
            if (left.votes != right.votes) return left.votes < right.votes;
            return left.minGap > right.minGap;
        });
        if (best == candidates.end())
        {
            LOGE("FName::ToString: no call sites with W2 = %u", kNameCapacity);
            return 0;
        }
        LOGI("FName::ToString = <Base> + 0x%lX (%zu votes, %zu candidates, gap %zu)",
             (unsigned long)(best->target - ue.base()), best->votes, candidates.size(), best->minGap);
        return best->target;
    }

    static sigjmp_buf &FaultJump() { static thread_local sigjmp_buf jump; return jump; }
    static bool &InCall() { static thread_local bool inCall = false; return inCall; }
    static struct sigaction &PreviousHandler(int sig)
    {
        static struct sigaction segv{}, bus{};
        return sig == SIGSEGV ? segv : bus;
    }

    static void OnFault(int sig, siginfo_t *info, void *ctx)
    {
        if (InCall())
        {
            InCall() = false;
            siglongjmp(FaultJump(), 1);
        }
        const struct sigaction &prev = PreviousHandler(sig);
        if (prev.sa_flags & SA_SIGINFO)
            prev.sa_sigaction(sig, info, ctx);
        else if (prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN)
            prev.sa_handler(sig);
        else
        {
            signal(sig, SIG_DFL);
            raise(sig);
        }
    }
};
