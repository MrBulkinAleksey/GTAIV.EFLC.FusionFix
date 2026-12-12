// OnyxOak modification project: Extra Night Shadows Fix and Better Headlights.
// Project direction, integration and visual testing by OnyxOak; Codex-assisted development.
// Modification notice: 2026-09-27. See ATTRIBUTION.md for upstream credits and GPL-3.0.
// Official release: https://www.nexusmods.com/gta4/mods/1459

namespace HeadlightEnhancement
{
    static SafetyHookMid brightnessHook;
    static const uintptr_t imageBase = GameBase();
    static std::atomic<uint32_t> retainedSubmissions{0};
    static bool brightnessInstalled = false;
    static bool retainAfterExit = false;
    // Every car's headlight intensity is multiplied by this once, after the player scaling and
    // the retained brightness, before high beams and the dual headlight split (Liberty's
    // Shadows 2.0.1 dims them by 15%).
    static float intensityScale = 1.0f;
    // Why the hook is or is not in place: another plugin that patches the same game code turns it
    // off at install.
    static std::string brightnessStatus = "not checked";
    // The radius of the beams is (floor(vehicle+F74) * bonus + base) * range. F74 climbs to 1 while
    // a player sits in the car and falls back to 0 once none does (CE 0xA4EA3B), so the bonus,
    // 20 m on top of a base of 10 m, is the player's alone: it was lost right after getting out,
    // a third of the driving reach with ConsistentBrightness, and for a second after getting in.
    // Both read from the instructions.
    static const float* pRadiusBonus = nullptr;
    static const float* pRadiusBase = nullptr;
    static std::string lightModesStatus = "off in the ini";
    static std::string shadowOriginStatus = "off in the ini";
    static std::atomic<uint32_t> shadowOriginsMoved{0}, shadowOriginCachesDropped{0};
    static std::string offscreenLightsStatus = "off in the ini";
    static fusionfix::DiagnosticsLog log;

    static std::string DumpBytes(uintptr_t address, size_t count)
    {
        std::ostringstream out;
        out << std::hex;
        for (size_t i = 0; i < count; ++i)
        {
            const auto byte = reinterpret_cast<const uint8_t*>(address)[i];
            out << (i ? " " : "") << (byte < 0x10 ? "0" : "") << unsigned(byte);
        }
        return out.str();
    }

    // The game code a hook relies on, checked before it is changed. Offsets are from the image
    // base; a failed check names the bytes found, so the log shows what another plugin or another
    // game version put there.
    class CodeCheck
    {
    public:
        template <size_t N>
        CodeCheck& Bytes(uintptr_t offset, const uint8_t (&bytes)[N])
        {
            return Expect(offset, N, !std::memcmp(reinterpret_cast<const void*>(imageBase + offset), bytes, N));
        }

        // A 4-byte absolute address operand.
        CodeCheck& Address(uintptr_t offset, uintptr_t target)
        {
            return Expect(offset, 4, *reinterpret_cast<const uint32_t*>(imageBase + offset) == imageBase + target);
        }

        // A 4-byte relative branch operand, counted from its end.
        CodeCheck& Branch(uintptr_t offset, uintptr_t target)
        {
            return Expect(offset, 4, offset + 4 + *reinterpret_cast<const int32_t*>(imageBase + offset) == target);
        }

        explicit operator bool() const { return differs.empty(); }
        std::string Status() const { return "game code differs: " + differs; }

    private:
        CodeCheck& Expect(uintptr_t offset, size_t count, bool matches)
        {
            if (!matches)
                differs += (differs.empty() ? "" : " | ") + DumpBytes(imageBase + offset, count);
            return *this;
        }

        std::string differs;
    };

    // Scales the range by the bonus as it would be with the ramp full, over what F74 leaves of it.
    static void KeepRadiusBonus(SafetyHookContext& regs, uintptr_t vehicle)
    {
        if (!pRadiusBonus || !pRadiusBase) return;
        const float bonus = *pRadiusBonus, base = *pRadiusBase;
        const float ramp = std::floor(*reinterpret_cast<const float*>(vehicle + 0xF74));
        const float kept = ramp * bonus + base;
        if (std::isfinite(bonus) && std::isfinite(kept) && bonus > 0 && kept > 0 && ramp < 1)
            regs.xmm4.f32[0] *= (bonus + base) / kept;
    }

    static void RetainAfterExit(SafetyHookContext& regs);

    static void Brightness(SafetyHookContext& regs)
    {
        if (retainAfterExit) RetainAfterExit(regs);
        const float intensity = regs.xmm1.f32[0];
        if (intensityScale != 1.0f && std::isfinite(intensity) && intensity >= 0)
            regs.xmm1.f32[0] = intensity * intensityScale;
    }

    static void RetainAfterExit(SafetyHookContext& regs)
    {
        const auto vehicle = static_cast<uintptr_t>(regs.esi);
        const auto driver = *reinterpret_cast<const uintptr_t*>(vehicle + 0xF50);
        if (driver)
        {
            // Same driver classification used by the original multiplier block.
            // Occupied cars have ALREADY received their original scaling.
            // F74 takes about a second to climb back to 1 after getting in, and the beams
            // reached a third as far until it did.
            if (!*reinterpret_cast<const uint8_t*>(driver + 0x218) &&
                 *reinterpret_cast<const uint8_t*>(driver + 0x219) &&
                 *reinterpret_cast<const uint8_t*>(imageBase + 0xC3CC4A))
                KeepRadiusBonus(regs, vehicle);
            return;
        }
        if (!PlayerCar::IsLast(vehicle) ||
            !*reinterpret_cast<const uint8_t*>(imageBase + 0xC3CC4A)) return;
        const float intensity = *reinterpret_cast<const float*>(imageBase + 0xC3CC74);
        const float range = *reinterpret_cast<const float*>(imageBase + 0xC3CC78);
        if (!std::isfinite(intensity) || !std::isfinite(range) ||
            intensity <= 0 || range <= 0 || intensity > 10 || range > 10) return;
        regs.xmm1.f32[0] *= intensity;
        regs.xmm4.f32[0] *= range;
        KeepRadiusBonus(regs, vehicle);
        ++retainedSubmissions;
    }

    static void WriteDiagnostics()
    {
        log.Write(std::ios::trunc, [](std::ostream& out, uint64_t) {
            out << "brightnessInstalled=" << brightnessInstalled
                << "\nbrightnessStatus=" << brightnessStatus
                << "\nretainAfterExit=" << retainAfterExit << " intensityScale=" << intensityScale
                << "\nretainedSubmissions=" << retainedSubmissions.load()
                << "\nlightModesStatus=" << lightModesStatus
                << "\nshadowOriginStatus=" << shadowOriginStatus
                << "\nshadowOriginsMoved=" << shadowOriginsMoved.load()
                << "\nshadowOriginCachesDropped=" << shadowOriginCachesDropped.load()
                << "\noffscreenLightsStatus=" << offscreenLightsStatus
                << "\ntrackedVehicle=" << (PlayerCar::Last() != 0) << '\n';
        });
    }

    static bool InstallBrightness(bool enabled, float scale)
    {
        retainAfterExit = enabled;
        intensityScale = std::isfinite(scale) ? std::clamp(scale, 0.0f, 4.0f) : 1.0f;
        if (!enabled && intensityScale == 1.0f)
        {
            brightnessStatus = "off in the ini";
            return false;
        }
        constexpr uint8_t driverBlock[]{
            0x74,0x33,0x8B,0x8E,0x50,0x0F,0,0,0x85,0xC9,0x74,0x29,
            0x80,0xB9,0x18,0x02,0,0,0,0x75,0x20,
            0x80,0xB9,0x19,0x02,0,0,0,0x74,0x17
        };
        // cmp byte ptr [0xC3CC49], 0
        const auto check = CodeCheck().Bytes(0x63FB42, driverBlock).Bytes(0x63FB77, {0x80,0x3D})
            .Address(0x63FB79, 0xC3CC49).Bytes(0x63FB7D, {0x00});
        if (!check)
        {
            brightnessStatus = check.Status();
            return false;
        }
        // Runs after original player-only scaling, before high-beam scaling.
        // Do not bypass or alter the original driver eligibility instructions.
        brightnessHook = safetyhook::create_mid(imageBase + 0x63FB77, Brightness);
        if (!brightnessHook)
        {
            brightnessStatus = "hook failed";
            return false;
        }
        // mulss xmm5, [bonus] / addss xmm5, [base] in the radius computation.
        // The ramp read: movss xmm2, [esi+F74].
        if (CodeCheck().Bytes(0x63FC45, {0xF3,0x0F,0x59,0x2D}).Bytes(0x63FC51, {0xF3,0x0F,0x58,0x2D})
                .Bytes(0x63FBAB, {0xF3,0x0F,0x10,0x96,0x74,0x0F,0x00,0x00}))
        {
            pRadiusBonus = *reinterpret_cast<const float* const*>(imageBase + 0x63FC49);
            pRadiusBase = *reinterpret_cast<const float* const*>(imageBase + 0x63FC55);
        }
        brightnessStatus = "installed";
        return true;
    }

    // Three light modes for the car the player drives: off, on and high beams. The game has the
    // headlights follow the time of day, and the player's tap on the headlight control only
    // flips the high beams (CE 0xA3F82F toggles vehicle+F19 & 2 and stores it at 0xA3F844).
    // The light code reads vehicle+10C2 & 3 as 0 time of day, 1 off, 2 on (CE 0xA43867), the
    // mode FORCE_CAR_LIGHTS sets, but some vehicles rewrite it every frame before that by the
    // time of day (CE 0xC3B880), so the mode is kept here per car and written into the field
    // right where it is read. At the store, the tap steps on -> high beams -> off -> on; until a
    // car has a mode of its own, whether its lights are on is what the game made of its lamps.
    struct LightMode
    {
        uint64_t token;
        uint8_t mode;
    };
    static LightMode lightModes[16]{};
    static uint32_t nextLightMode = 0;
    static SafetyHookMid lightModeHook, lightModeApplyHook, highBeamTimeoutHook;
    static const uint32_t* pGameTime = nullptr;

    static LightMode* FindLightMode(uint64_t token)
    {
        for (auto& entry : lightModes)
            if (entry.token == token)
                return &entry;
        return nullptr;
    }

    // Runs at the store of the toggled flags, inside the headlight function (ebp its frame,
    // ebp+10 and ebp+14 its left and right lamp, 1 where lit).
    static void StepLightMode(SafetyHookContext& regs)
    {
        const auto vehicle = static_cast<uintptr_t>(regs.esi);
        const auto token = PlayerCar::VehicleToken(vehicle);
        if (!token) return;
        auto entry = FindLightMode(token);
        if (!entry)
        {
            entry = &lightModes[nextLightMode++ % std::size(lightModes)];
            *entry = { token, 0 };
        }
        const auto old = *reinterpret_cast<const uint8_t*>(vehicle + 0xF19);
        const bool lit = *reinterpret_cast<const uint8_t*>(regs.ebp + 0x10) == 1 ||
                         *reinterpret_cast<const uint8_t*>(regs.ebp + 0x14) == 1;
        const bool on = entry->mode == 2 || (entry->mode == 0 && lit);
        auto lights = static_cast<uint8_t>(regs.ecx & 0xFF);
        if (!on)
        {
            entry->mode = 2;
            lights &= ~2;
        }
        else if (old & 2)
        {
            entry->mode = 1;
            lights &= ~2;
        }
        else
        {
            entry->mode = 2;
            lights |= 2;
        }
        regs.ecx = (regs.ecx & ~0xFFu) | lights;
    }

    // Runs at the read of vehicle+10C2 in the light code, esi the vehicle.
    static void ApplyLightMode(SafetyHookContext& regs)
    {
        if (!nextLightMode) return;
        const auto vehicle = static_cast<uintptr_t>(regs.esi);
        const auto entry = FindLightMode(PlayerCar::VehicleToken(vehicle));
        if (!entry || !entry->mode) return;
        auto& mode = *reinterpret_cast<uint8_t*>(vehicle + 0x10C2);
        mode = static_cast<uint8_t>((mode & ~3) | entry->mode);
    }

    // The game switches off high beams 40 s after they went on where the time of day keeps the
    // lights off (CE 0xA3F868, only with the player at the wheel); lights forced on keep them.
    // Runs at "add eax, 40000" with eax the switch-on time.
    static void KeepForcedHighBeams(SafetyHookContext& regs)
    {
        if ((*reinterpret_cast<const uint8_t*>(regs.esi + 0x10C2) & 3) == 2)
            regs.eax = *pGameTime;
    }

    static void InstallLightModes(bool enabled)
    {
        if (!enabled) return;
        // mov al,[esi+F19] / mov cl,al / shr cl,1 / not cl / add cl,cl / xor cl,al / and cl,2 /
        // xor cl,al / mov [esi+F19],cl
        constexpr uint8_t toggle[]{
            0x8A,0x86,0x19,0x0F,0,0,0x8A,0xC8,0xD0,0xE9,0xF6,0xD1,0x02,0xC9,
            0x32,0xC8,0x80,0xE1,0x02,0x32,0xC8,0x88,0x8E,0x19,0x0F,0,0
        };
        // test [esi+F15],1 / jnz / mov cl,[esi+F19] / test cl,2 / jz / mov eax,[esi+F30] /
        // mov edx,[esp+1C] / add eax,9C40 / cmp [game time],eax / jbe
        constexpr uint8_t timeout[]{
            0xF6,0x86,0x15,0x0F,0,0,0x01,0x75,0x2D,
            0x8A,0x8E,0x19,0x0F,0,0,0xF6,0xC1,0x02,0x74,0x22,
            0x8B,0x86,0x30,0x0F,0,0,0x8B,0x54,0x24,0x1C,
            0x05,0x40,0x9C,0,0,0x39,0x05
        };
        // mov al,[esi+10C2] / xor cl,cl / mov [esp+6C],ecx / and al,3
        constexpr uint8_t read[]{0x8A,0x86,0xC2,0x10,0,0,0x32,0xC9,0x89,0x4C,0x24,0x6C,0x24,0x03};
        constexpr uintptr_t timeoutAt = 0x63F868, gameTimeAt = timeoutAt + sizeof(timeout);
        const auto check = CodeCheck().Bytes(0x63F82F, toggle).Bytes(timeoutAt, timeout)
            .Address(gameTimeAt, 0xD735B4).Bytes(gameTimeAt + 4, {0x76}).Bytes(0x643867, read);
        if (!check)
        {
            lightModesStatus = check.Status();
            return;
        }
        pGameTime = reinterpret_cast<const uint32_t*>(imageBase + 0xD735B4);
        lightModeHook = safetyhook::create_mid(imageBase + 0x63F844, StepLightMode);
        lightModeApplyHook = safetyhook::create_mid(imageBase + 0x643867, ApplyLightMode);
        highBeamTimeoutHook = safetyhook::create_mid(imageBase + 0x63F886, KeepForcedHighBeams);
        lightModesStatus = lightModeHook && lightModeApplyHook && highBeamTimeoutHook ? "installed" : "hook failed";
    }

    // Both lit lamps of a car make one beam from the point between them (CE 0xA3FCA5: the two
    // lamp bones averaged, then 0xA3E070), and its shadow is drawn from there too, so a hand by
    // one lamp, a few centimetres from that point, took up half of what it sees and cut away
    // half of the beam with a hard edge down the middle. Sliding the beam (191e631, dropped) or
    // only its shadow (c49f045) towards the lamp on the player's side moved the cut to the other
    // side of the hand: anything right by the point a shadow is drawn from cuts it in half.
    // The shadow of every car's headlights is now drawn from further back along the beam, inside
    // the car, so a hand at a lamp is that far from it and casts a shadow of its own size, while
    // things further out are hardly shadowed differently. The light stays where it is: the shadow
    // selection copies the light's position into its slot (0x92810D, slots at 0x119F100 +
    // n * 0x110, position at +0xC0, direction at +0xD0, radius at +0xE0), and both the shadow map
    // (0xD784C6 -> 0x925070 / 0x924E50, the paraboloid matrices at +0x40) and the lighting's
    // lookup of it are built from the slot, while the light is lit from its own position.
    static float shadowOriginBack = 0.0f;
    static SafetyHookMid shadowOriginHook;

    // A slot moved last time and not filled anew since (the selection skips frames, leaving its
    // slots as they were) still holds the moved position and radius, so it moves from those it
    // had before.
    struct MovedSlot
    {
        uint32_t key = 0;
        float base[4]{}; // position, radius
        float moved[4]{};
    };
    static std::array<MovedSlot, 8> movedSlots{};
    // Another origin for a slot's light, by its key (PairedLampDistance, Lighting20::Pairs: a lamp of two on one post
    // draws the map both share from between them): out gets the position and radius from the light's own in base.
    static bool (*slotOrigin)(uint32_t key, const float base[4], float out[4]) noexcept = nullptr;

    // The light's own position for a slot moved here, else the slot's: what the lamp's state is known by elsewhere
    // (the box shadows' lamps by where they stand).
    static void SlotLightPosition(uint32_t n, const float* slotPosition, float out[3])
    {
        const auto& moved = n < movedSlots.size() ? movedSlots[n] : MovedSlot{};
        const bool isMoved = moved.key && !std::memcmp(slotPosition, moved.moved, sizeof(float) * 3);
        std::copy_n(isMoved ? moved.base : slotPosition, 3, out);
    }

    static bool IsHeadlightBeam(uint32_t key)
    {
        const auto lights = *reinterpret_cast<const rage::CLightSource* const*>(imageBase + 0xC3EED8);
        const auto count = *reinterpret_cast<const uint32_t*>(imageBase + 0x110E240);
        if (!lights) return false;
        constexpr uint32_t beam = rage::LF_VEHICLE | rage::LF_DYNAMIC_SHADOW;
        for (uint32_t i = 0; i < count && i < 0x280; ++i)
            if (static_cast<uint32_t>(lights[i].mCastShadows) == key)
                return lights[i].mType == rage::LT_SPOT && (lights[i].mFlags & beam) == beam;
        return false;
    }

    // At the end of the shadow selection (CE 0x9280C1, also where it leaves early on the frames
    // it skips). The cached map of the static scene a slot may start from was drawn from the
    // light's own position and would not match, so a moved slot draws without it (0x925BD0
    // clears the map instead) and draws the static scene itself.
    static void MoveShadowOrigins(SafetyHookContext&)
    {
        for (uint32_t n = 1; n < 8; ++n)
        {
            const auto slot = imageBase + 0xD9F100 + n * 0x110;
            auto position = reinterpret_cast<float*>(slot + 0xC0);
            auto& radius = *reinterpret_cast<float*>(slot + 0xE0);
            const auto direction = reinterpret_cast<const float*>(slot + 0xD0);
            const auto key = *reinterpret_cast<const uint32_t*>(slot + 0xF8);
            const bool active = *reinterpret_cast<const uint8_t*>(slot + 0xED) != 0;
            auto& moved = movedSlots[n];
            float base[4] = { position[0], position[1], position[2], radius };
            const float now[4] = { position[0], position[1], position[2], radius };
            if (moved.key && moved.key == key && !std::memcmp(now, moved.moved, sizeof(now)))
                std::copy(std::begin(moved.base), std::end(moved.base), base);
            moved = {};
            float origin[4];
            const bool beam = active && key && shadowOriginBack > 0.0f && IsHeadlightBeam(key);
            const bool other = active && key && !beam && slotOrigin && slotOrigin(key, base, origin);
            if (!beam && !other)
            {
                std::copy(base, base + 3, position);
                radius = base[3];
                continue;
            }
            if (beam)
            {
                for (int i = 0; i < 3; ++i)
                    position[i] = base[i] - direction[i] * shadowOriginBack;
                radius = base[3] + shadowOriginBack;
            }
            else
            {
                std::copy(origin, origin + 3, position);
                radius = origin[3];
            }
            moved.key = key;
            std::copy(std::begin(base), std::end(base), moved.base);
            std::copy(position, position + 3, moved.moved);
            moved.moved[3] = radius;
            auto& cache = *reinterpret_cast<int32_t*>(slot + 0xF0);
            if (cache != -1)
            {
                cache = -1;
                ++shadowOriginCachesDropped;
            }
            ++shadowOriginsMoved;
        }
    }

    // back: ShadowBehindLamps; others: another feature moves slots too (slotOrigin), so the hook goes in without it
    static void InstallShadowOrigin(float back, bool others = false)
    {
        if (!(back > 0.0f) && !others) return;
        shadowOriginBack = (std::max)(back, 0.0f);
        // mov [esi-8], eax (the slot's position from the light's) at 0x92810D, the slots' bounds
        // at 0x928065 and 0x9280B9, the light list at 0x92807C, and mov ecx, [esp+BC] where the
        // selection ends
        const auto check = CodeCheck()
            .Bytes(0x52810D, {0x89,0x46,0xF8}).Bytes(0x528065, {0xBE}).Address(0x528066, 0xD9F2D8)
            .Bytes(0x5280B9, {0x81,0xFE}).Address(0x5280BB, 0xD9FA48)
            .Bytes(0x52807C, {0x8B,0x0D}).Address(0x52807E, 0xC3EED8)
            .Bytes(0x5280C1, {0x8B,0x8C,0x24,0xBC,0x00,0x00,0x00});
        if (!check)
        {
            shadowOriginStatus = check.Status();
            return;
        }
        auto hook = safetyhook::MidHook::create(imageBase + 0x5280C1, MoveShadowOrigins);
        if (!hook)
        {
            shadowOriginStatus = "hook failed";
            return;
        }
        shadowOriginHook = std::move(*hook);
        shadowOriginStatus = "installed";
    }

    // CE normally reaches A4491E only for a vehicle in the entity update list
    // (vehicle+28 bit 0x20) AND visible to a render phase (A43616). Inspect
    // both before AE6EE0 consumes the list and clears the membership bits.
    // Leave the list and the phase mask untouched.
    static SafetyHookMid offscreenBeamHook;
    static float offscreenLightsDistance = 100.0f;
    static int offscreenLightsMode = 0;

    static void SubmitMissingBeam(uintptr_t car, const float (&camera)[3], uint32_t phases, bool player)
    {
        const auto flags = *reinterpret_cast<const uint32_t*>(car + 0x28);
        if (!(flags & 0x10)) return;
        const bool seen = (*reinterpret_cast<const uint32_t*>(car + 8) & phases) != 0;
        if ((flags & 0x20) && seen)
        {
            if (player)
            {
                BeamTrace::Mark(BeamTrace::CarSeen);
                BeamTrace::Mark(BeamTrace::LightsMade);
            }
            return;
        }

        // Only the ordinary car path (CE C33DD0 -> CEBF00, damage mask 0).
        // Other vehicle classes have different bone layouts and light calls.
        const auto vtable = *reinterpret_cast<const uintptr_t*>(car);
        if (!vtable || *reinterpret_cast<const uintptr_t*>(vtable + 0x84) != imageBase + 0x833DD0 ||
            *reinterpret_cast<const uint32_t*>(car + 0x1304) != VEHICLETYPE_AUTOMOBILE) return;
        const auto matrix = CEntity::GetMatrix(car);
        const auto handler = *reinterpret_cast<const uintptr_t*>(car + 0x34);
        if (!matrix || !handler || !*reinterpret_cast<const uintptr_t*>(handler + 4)) return;
        const float dx = matrix[12] - camera[0], dy = matrix[13] - camera[1], dz = matrix[14] - camera[2];
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (!(d2 <= offscreenLightsDistance * offscreenLightsDistance)) return;

        // A436A3..A436F4: the native beam fade. The spot submission still
        // tests the light volume against the viewport, including offscreen origins.
        const float distance = std::sqrt(d2);
        const float slope = *reinterpret_cast<const float*>(imageBase + 0xC3CCB0);
        const float fade = std::clamp((80.0f - distance) * slope, 0.0f, 1.0f) * std::clamp(2.0f - dz, 0.0f, 1.0f);
        if (!(fade > 0.0f)) return;
        const auto byte = [car](uintptr_t offset) { return *reinterpret_cast<const uint8_t*>(car + offset); };
        const auto entry = nextLightMode ? FindLightMode(PlayerCar::VehicleToken(car)) : nullptr;
        const unsigned mode = entry && entry->mode ? entry->mode : (byte(0x10C2) & 3u);
        const bool high = (byte(0xF19) & 2) != 0;
        if (mode == 1) return;
        if (!high && mode != 2)
        {
            if (!(byte(0xF14) & 8)) return;
            const auto timeLights = reinterpret_cast<bool(__thiscall*)(uintptr_t)>(imageBase + 0x6497A0);
            if (!timeLights(car)) return;
        }
        const int left = byte(0x1190) == 0, right = byte(0x1191) == 0;
        if (!left && !right) return;
        const int modelIndex = *reinterpret_cast<const int16_t*>(car + 0x2E);
        if (modelIndex < 0) return;
        const auto model = reinterpret_cast<const uintptr_t*>(imageBase + 0xE95CD8)[modelIndex];
        if (!model || !*reinterpret_cast<const uintptr_t*>(model + 0xCC)) return;

        // Same nine arguments as A448E1..A4491E. The native headlight routine
        // owns bone transforms, single/dual beams, high beams and shadow keys.
        const float corona = std::clamp((distance - 50.0f) * 0.003f, 0.0f, 0.75f) + 0.1875f;
        using Headlights = void(__thiscall*)(uintptr_t, int, int, int, int, float, float, uintptr_t, const float*, int);
        if (player) BeamTrace::Mark(BeamTrace::LightsMade);
        reinterpret_cast<Headlights>(imageBase + 0x63F5E0)(car, 0x32, 0x33, left, right, fade, corona, model, matrix, high);
    }

    static void OffscreenBeams(SafetyHookContext&) noexcept
    {
        const fusionfix::shadows::FloatingPointState fp;
        if (*reinterpret_cast<const uint8_t*>(imageBase + 0xEE21F4)) return;
        const auto pool = CVehicle::GetCheckedVehiclePool();
        if (!pool || pool->m_nStorageSize < 0x1308) return;
        const auto last = PlayerCar::Last();
        if (offscreenLightsMode == 1 && !last) return;
        float camera[3];
        if (!GameCamera::Position(camera)) return;
        const uint32_t phases = *reinterpret_cast<const uint32_t*>(imageBase + 0x119B75C);
        if (offscreenLightsMode == 1)
            SubmitMissingBeam(last, camera, phases, true);
        else
            CVehicle::ForEachVehicle([&](uintptr_t car) { SubmitMissingBeam(car, camera, phases, car == last); });
    }

    static void InstallOffscreenLights(int mode, float distance)
    {
        if (mode != 1 && mode != 2) return;
        offscreenLightsMode = mode;
        offscreenLightsDistance = distance;
        const auto check = CodeCheck()
            .Bytes(0x6435FA, {0x80,0x3D}).Address(0x6435FC, 0xEE21F4)
            .Bytes(0x643616, {0xA1}).Address(0x643617, 0x119B75C)
            .Bytes(0x64361B, {0x85,0x46,0x08,0x0F,0x84}).Branch(0x643620, 0x644CAA)
            .Bytes(0x6436AB, {0xF3,0x0F,0x10,0x2D}).Address(0x6436AF, 0xC3CCB0)
            .Bytes(0x6437B2, {0x8B,0x04,0x85}).Address(0x6437B5, 0xE95CD8)
            .Bytes(0x6437D6, {0xE8}).Branch(0x6437D7, 0x6497A0)
            .Bytes(0x644797, {0x80,0xBE,0x91,0x11,0,0,0})
            .Bytes(0x6447C5, {0x80,0xBE,0x90,0x11,0,0,0})
            .Bytes(0x644916, {0xFF,0x74,0x24,0x28,0x6A,0x33,0x6A,0x32,0xE8}).Branch(0x64491F, 0x63F5E0)
            .Bytes(0x63F5E0, {0x55,0x8B,0xEC,0x83,0xE4,0xF0,0x81,0xEC,0xC8,0,0,0})
            .Bytes(0x63FF1C, {0xC2,0x24,0})
            .Bytes(0x6E6EF3, {0x0F,0xB7,0x3D}).Address(0x6E6EF6, 0x1215474)
            .Bytes(0x6E6F2D, {0x83,0x66,0x28,0xDF});
        if (!check)
        {
            offscreenLightsStatus = check.Status();
            return;
        }
        offscreenBeamHook = safetyhook::create_mid(imageBase + 0x6E6EF3, OffscreenBeams);
        offscreenLightsStatus = !offscreenBeamHook ? "beam hook failed" :
            mode == 1 ? "headlights of the player's car" : "headlights of nearby cars";
    }
}
