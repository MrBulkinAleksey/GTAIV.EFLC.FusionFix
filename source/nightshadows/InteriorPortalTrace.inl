// Included in PlayerShadowAllocation. CE addresses and traversal semantics in tools/ce_interior_portals.md.
// Diagnostic only. Neither selection nor DXR consumes these observations.
namespace InteriorPortalTrace
{
    using Trace = fusionfix::shadows::ShadowSlotTrace;
    using Gain = fusionfix::shadows::SlotGain;
    enum class Site { Visit, Clip, All };
    struct Event {
        Site site{};
        int interior{}, room{}, depth{}, camera{}, cameraRoom{}, parent{}, parentRoom{}, ordinal{-1};
        bool passed{};
    };
    struct Lamp {
        uint32_t key{};
        int interior{}, room{}, slot{-1}, origin{};
        Gain raw{}, gain{};
        uint8_t caster{};
        bool casterInView{};
    };
    struct Frame {
        uint32_t id{};
        unsigned events{}, lamps{}, selections{};
        bool incomplete{};
        std::array<Event, 128> path{};
        std::array<Lamp, 64> lights{};
    };
    static std::atomic<bool> active{false};
    static SafetyHookMid visitHook, clipHook, allHook;
    static uintptr_t poolGlobal;
    static std::mutex mutex;
    static std::array<Frame, 4> frames;

    // Both producers use the game's frame counter. Never borrow a neighbouring frame's path.
    static Frame& Get(uint32_t id) noexcept
    {
        auto& f = frames[id % frames.size()];
        if (f.id != id) {
            f.id = id;
            f.events = f.lamps = f.selections = 0;
            f.incomplete = false;
        }
        return f;
    }

    static uint32_t Word(uintptr_t address) noexcept { return *reinterpret_cast<const uint32_t*>(address); }

    // Keep guarded CE reads separate from the lock and from anything with a destructor.
    static bool Read(const SafetyHookContext& r, Event& e, bool& incomplete) noexcept
    {
        __try {
            const auto view = e.site == Site::All ? Word(r.ebp + 0x10) : r.edi;
            if (!view || view != Word(gameBase + 0x1201088)) return false;
            e.interior = InteriorHandle(r.esi, poolGlobal);
            if (!e.interior) incomplete = true;
            if (e.site == Site::All) return true;
            e.depth = Word(r.ebp + 0x1C);
            if (e.site == Site::Clip) {
                e.room = Word(r.esp + 0x18);
                e.ordinal = Word(r.esp + 0x10);
                e.passed = (r.eax & 0xFF) != 0;
                return true;
            }
            e.room = r.eax;
            const auto context = Word(r.ebp + 0xC);
            const auto camera = Word(context + 0x30);
            e.camera = camera ? InteriorHandle(camera, poolGlobal) : 0;
            e.cameraRoom = Word(context + 0x38);
            if (camera && !e.camera) incomplete = true;
            const auto caller = Word(r.ebp + 4) - gameBase;
            if (caller == 0x610C5B || caller == 0x610B60) {
                // Six arguments, return address and saved EBP precede the parent's locals.
                e.parent = InteriorHandle(Word(Word(r.ebp) + 8), poolGlobal);
                e.parentRoom = Word(r.ebp + 0x38);
                e.ordinal = Word(r.ebp + 0x30);
                if (!e.parent) incomplete = true;
            } else if (caller != 0x611265 && caller != 0x6114E8) incomplete = true;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { incomplete = true; return true; }
    }

    template<Site site>
    static void Capture(SafetyHookContext& r) noexcept
    {
        if (!active.load(std::memory_order_acquire)) return;
        const FloatingPointState fp;
        Event event{site};
        const uint32_t id = *CTimer::m_frameCount;
        bool incomplete = false;
        if (!Read(r, event, incomplete)) return;
        std::lock_guard lock(mutex);
        auto& f = Get(id);
        if (incomplete || f.events == f.path.size()) f.incomplete = true;
        else f.path[f.events++] = event;
    }

    static void Selection(uint32_t id, const std::array<Trace::Selected, 7>& slots) noexcept
    {
        if (!active.load(std::memory_order_acquire)) return;
        std::lock_guard lock(mutex);
        auto& f = Get(id);
        ++f.selections;
        f.lamps = 0;
        const auto& lights = slotTrace.Observations();
        for (unsigned index = 0; index < lights.size(); ++index) {
            const auto& l = lights[index];
            if (!l.observed || l.kind || l.interior <= 0) continue;
            if (f.lamps == f.lights.size()) { f.incomplete = true; break; }
            auto& lamp = f.lights[f.lamps++];
            lamp = {l.key, l.interior, l.room, -1, l.origin, l.raw, l.gain, l.caster, l.casterInView};
            for (int i = 0; i < 7; ++i)
                if (slots[i].index == static_cast<int>(index) && slots[i].key == l.key) lamp.slot = i;
        }
    }

    static const char* Visit(const Frame& f, const Lamp& l) noexcept
    {
        if (!l.room) return "limbo";
        if (l.room < 0 || l.room >= 0x3F) return "special";
        if (f.incomplete || f.selections != 1) return "unknown";
        bool interior = false, visited = false, fallback = false;
        for (unsigned i = 0; i < f.events; ++i) {
            const auto& e = f.path[i];
            if (e.interior != l.interior || e.site == Site::Clip) continue;
            if (e.site == Site::All) return "all";
            interior = true;
            if (e.room != l.room) continue;
            if (e.depth < 10) visited = true;
            else fallback = true;
        }
        if (visited) return "visited";
        if (fallback) return "fallback";
        return interior ? "unseen" : "unknown";
    }

    static void Report(const Frame& f)
    {
        if (!f.lamps && !f.events && !f.incomplete) return;
        std::string body = std::format("selections={} incomplete={}", f.selections, f.incomplete);
        for (unsigned i = 0; i < f.events; ++i) {
            const auto& e = f.path[i];
            if (e.site == Site::All) body += std::format(" all={}", e.interior);
            else if (e.site == Site::Clip)
                body += std::format(" clip={}:{}#{}:{}", e.interior, e.room, e.ordinal, e.passed ? "pass" : "fail");
            else {
                if (!e.depth) body += std::format(" camera={}:{}", e.camera, e.cameraRoom);
                else body += std::format(" from={}:{}#{}", e.parent, e.parentRoom, e.ordinal);
                body += std::format(" visit={}:{}@{}", e.interior, e.room, e.depth);
            }
        }
        const auto gain = [](Gain g) { return g == Gain::InView ? "in" : g == Gain::OffScreen ? "off" : "none"; };
        for (unsigned i = 0; i < f.lamps; ++i) {
            const auto& l = f.lights[i];
            body += std::format(" lamp={:08x},{}:{},{},origin={},slot={},raw={},gain={}",
                l.key, l.interior, l.room, Visit(f, l), l.origin, l.slot, gain(l.raw), gain(l.gain));
            if (l.caster) body += std::format(",caster={}{}", l.caster == 1 ? "vehicle" : "ped", l.casterInView ? "" : "_off");
        }
        static std::string previous;
        static uint32_t last{};
        if (previous == body && f.id - last < 60) return;
        slotTrace.Status(std::format("portals f={} {}", f.id, body));
        previous = std::move(body);
        last = f.id;
    }

    // Game thread. Allow either producer to arrive first and format outside the capture lock.
    static void Drain(uint32_t now) noexcept
    {
        if (!active.load(std::memory_order_acquire)) return;
        for (unsigned age : {3u, 2u}) {
            Frame copy;
            {
                std::lock_guard lock(mutex);
                auto& f = frames[(now - age) % frames.size()];
                if (f.id != now - age || (!f.events && !f.selections && !f.incomplete)) continue;
                copy = f;
                f.events = f.selections = f.lamps = 0;
                f.incomplete = false;
            }
            try { Report(copy); } catch (...) { active.store(false); return; }
        }
    }

    static bool Matches() noexcept
    {
        __try {
            return !std::memcmp(reinterpret_cast<const void*>(gameBase + 0x6104D1), "\x3B\x3D", 2) &&
                Word(gameBase + 0x6104D3) == gameBase + 0x1201088 &&
                !std::memcmp(reinterpret_cast<const void*>(gameBase + 0x6104EB), "\x50\x8B\xCE\xE8\x7D\xE5\x07\x00", 8) &&
                !std::memcmp(reinterpret_cast<const void*>(gameBase + 0x610A4C), "\x88\x44\x24\x17\x84\xC0\x75\x0A", 8) &&
                !std::memcmp(reinterpret_cast<const void*>(gameBase + 0x610E5D), "\x57\x8B\xCE\xE8\x6B\xDC\x07\x00", 8);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    static const char* Start(int mode)
    {
        if (mode != 2 || !nativeLampPriority || !ready.load()) return "needs_active_slot_allocation_2_and_lamp_view_priority";
        if (!CTimer::m_frameCount || !Matches() || !(poolGlobal = InteriorPoolGlobal())) return "guard_failed";
        using Hook = safetyhook::MidHook;
        auto visit = Hook::create(gameBase + 0x6104EB, Capture<Site::Visit>, Hook::StartDisabled);
        auto clip = Hook::create(gameBase + 0x610A4C, Capture<Site::Clip>, Hook::StartDisabled);
        auto all = Hook::create(gameBase + 0x610E5D, Capture<Site::All>, Hook::StartDisabled);
        if (!visit || !clip || !all) return "create_failed";
        visitHook = std::move(*visit);
        clipHook = std::move(*clip);
        allHook = std::move(*all);
        if (!visitHook.enable() || !clipHook.enable() || !allHook.enable()) return "enable_failed";
        active.store(true, std::memory_order_release);
        return "enabled";
    }

    static void Install(int mode) noexcept
    {
        try { slotTrace.Status(std::format("portals install={}", Start(mode))); }
        catch (...) { OutputDebugStringW(L"FusionFix portal trace initialization failed.\n"); }
    }
}
