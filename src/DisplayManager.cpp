#include "PCH.h"

#include "DisplayManager.h"

#include "Config.h"
#include "InputHandler.h"
#include "Logger.h"
#include "Panel.h"
#include "SceneGraph.h"
#include "SFEngine.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <thread>

namespace Display
{
    using Slots::MAX_SLOTS;

    //============= State & Context =============
    SlotState g_state[Slots::MAX_INDEX];

    // The equipped weapon's own holstered model, borrowed from the engine and
    // parked at its favourite slot while sheathed (see AdoptTick).
    struct AdoptedModel
    {
        RE::NiPointer<RE::NiAVObject> mount;       // holster node being repositioned
        RE::NiPointer<RE::NiAVObject> mountParent; // its parent at adoption time
        RE::NiPointer<RE::NiAVObject> weapon;      // the engine's weapon root on it
        RE::NiTransform               mountLocal;  // its original local transform
        RE::NiPointer<RE::NiAVObject> bone;        // our slot bone while adopted
        int                           slot = -1;
        std::uint32_t                 form = 0;
    };
    static AdoptedModel g_adopted;

    std::recursive_mutex g_tablesMutex;
    std::atomic<bool>    g_dirty{ true };
    std::atomic<bool>    g_modFirstPerson{ false };
    std::atomic<bool>    g_modThirdPerson{ true };
    std::atomic<bool>    g_showFavorites{ true };

    bool g_hideAll = false;
    bool g_inPA = false;
    bool g_playerInBed = false;
    bool g_noBodyArmor = false;
    bool g_playerWeaponDrawn = false;

    // The game's own animation events ("weaponDraw"/"weaponSheathe") are the
    // authoritative drawn state; geometry is only the fallback for the time
    // before the first event of a session.
    std::atomic<bool> g_animStateKnown{ false };
    std::atomic<bool> g_animDrawn{ false };

    std::uint32_t g_armorForm = 0;
    std::uint32_t g_packForm = 0;
    std::uint32_t g_overTorsoForm = 0;
    std::uint32_t g_overLLegForm = 0;
    std::uint32_t g_overRLegForm = 0;

    namespace
    {
        bool                    g_ready = false;
        std::vector<std::string> g_openMenus;

        // Menus that build item 3D from the shared weapon templates: equip
        // menus (equip preview), crafting (mod preview), item lists that
        // render the highlighted weapon, and the favorites wheel, which
        // equips the highlighted weapon as it closes. Stowing while they are
        // open is what lets that build find the OMOD templates free.
        constexpr const char* kWeaponBuildMenus[] = {
            "InventoryMenu", "CraftingMenu", "ExamineMenu", "BarterMenu", "ContainerMenu",
            "FavoritesMenu"
        };

        // The model DB only hands out OMOD models the game has already loaded
        // for this weapon, so a display completed on one test pass can still be
        // missing parts until the weapon is drawn (or previewed) once. The
        // probes are cheap DB lookups and stop by themselves once nothing is
        // refused, so they run until the weapon/parts change instead of
        // expiring after a couple of minutes.
        constexpr int kPartRetryLimit   = 240;
        constexpr int kPartRetryDelayMs = 1500;

        static int PartRetryDelay(int a_retry)
        {
            int delay = kPartRetryDelayMs;
            for (int i = 1; i < a_retry && delay < 2000; ++i) {
                delay *= 2;
            }
            // A refused model usually becomes loadable once the cell finishes
            // streaming after a load screen; waiting half a minute (the old
            // 30 s cap) left the slots empty long after the game was ready.
            return std::min(delay, 2000);
        }

        // Set while the draw/holster key is held so no restore parents the
        // shared templates into the window where the engine builds the held
        // weapon.
        bool g_drawKeyDown = false;

        // The game builds the held weapon from the shared OMOD templates in
        // the frames after a draw, an equip or a wheel selection. A display
        // restored in that window takes a template back and the hand ends up
        // with the bare stub receiver, so every build is bracketed by a
        // deadline during which nothing may be restored or rebuilt.
        std::atomic<long long> g_buildWindowUntilMs{ 0 };
        constexpr int          kBuildWindowDrawMs  = 2500;
        constexpr int          kBuildWindowMenuMs  = 1200;
        constexpr int          kBuildWindowWheelMs = 3000;
        // Bridges the gap until the held model appears, which can take well
        // over a second on a slow draw; the weapon-state event extends it.
        constexpr int          kBuildWindowPollMs  = 1500;
        // The engine rebuilds the holstered model right after the weapon goes
        // back. The drawn flag can flicker past a tick when a draw is cut
        // short, so the release edge opens the window itself instead of
        // relying on the tick transition alone.
        constexpr int          kBuildWindowHolsterMs = 1200;

        static long long NowMs()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

        static void BeginWeaponBuildWindow(int a_ms, const char* a_reason)
        {
            const long long until = NowMs() + a_ms;
            const long long was   = g_buildWindowUntilMs.load();
            long long       cur   = was;
            while (cur < until) {
                if (g_buildWindowUntilMs.compare_exchange_weak(cur, until)) {
                    break;
                }
            }
            // The engine sends equip events in pairs; only a real extension is
            // worth logging and scheduling another reconcile.
            if (until <= was + 200) {
                return;
            }
            VF_VLOG("weapon build window: {} ms ({})", a_ms, a_reason);
            // Rebuild whatever stayed cached once the window is over.
            RequestReconcile(a_ms + 100);
        }

        // The hand model appearing means the build got its receiver; the OMOD
        // parts follow immediately, so the remaining window only needs to
        // cover their attach.
        static void ShortenWeaponBuildWindow(int a_ms, const char* a_reason)
        {
            const long long until = NowMs() + a_ms;
            long long       cur   = g_buildWindowUntilMs.load();
            while (cur > until) {
                if (g_buildWindowUntilMs.compare_exchange_weak(cur, until)) {
                    break;
                }
            }
            if (cur > until) {
                VF_VLOG("weapon build window shortened to {} ms ({})", a_ms, a_reason);
            }
        }

        static bool WeaponBuildWindowActive()
        {
            return NowMs() < g_buildWindowUntilMs.load();
        }

        // Marks the moment a draw starts. The engine can take longer than the
        // polled build window to mount the held model, so until it has been up
        // for a while no display may be rebuilt or restored: the game is still
        // grafting the shared OMOD templates into the hand weapon, and taking
        // one back leaves the hand disassembled.
        std::atomic<long long> g_drawIntentMs{ 0 };
        constexpr int          kDrawSettleMs = 1500;
        // Set once the held model has appeared since the last draw attempt;
        // lets the hide pass stop treating a finished draw as pending.
        std::atomic<bool> g_drawModelSeen{ false };

        static void MarkDrawIntent()
        {
            g_drawModelSeen.store(false);
            g_drawIntentMs.store(NowMs());
            // Our own draw input means the weapon is (about to be) out: hide
            // its slot right away instead of waiting for the detector to
            // stabilise, otherwise the same pistol shows in hand and on the
            // belt at once.
            g_playerWeaponDrawn = true;
        }

        static bool DrawSettling()
        {
            const long long at = g_drawIntentMs.load();
            return at != 0 && NowMs() - at < kDrawSettleMs;
        }

        // The form the engine currently keeps in hand. A cached display of that
        // form must never go back into the tree while the weapon is drawn, even
        // when its slot's own equipped flag has not been refreshed yet.
        std::atomic<std::uint32_t> g_equippedForm{ 0 };

        // Re-enumerating every cached weapon's OMOD list costs a full extra-data
        // walk per slot, and reconciles run several times per transition. The
        // mods of an instance only change through equip or a crafting/examine
        // menu, so the part hashes are recomputed only when one of those set
        // this flag.
        std::atomic<bool> g_rehash{ true };

        struct Want
        {
            RE::TESBoundObject*   object{ nullptr };
            bool                  equipped{ false };
            bool                  weapon{ false };
            RE::TBO_InstanceData* instanceData{ nullptr };
            RE::ExtraDataList*    extra{ nullptr };
        };

        struct Delayed
        {
            std::chrono::steady_clock::time_point due;
            std::function<void()>                fn;
        };

        std::mutex              g_schedMutex;
        std::condition_variable g_schedCv;
        std::vector<Delayed>    g_schedQueue;
    }

    static void Tick();
    static void PollDrawKey();
    static void ProcessInput();
    static void ToggleCustomEquip(int index);
    static void ToggleGroupEquip(int index);
    static bool EquippedForm(std::uint32_t formID);
    static void RetireSlot(RE::NiAVObject* root, int slot);
    static void UpdateVisibility(int slot);
    static bool IsFirstPerson();
    static void ProbeFailedParts();

    //============= Wear Context =============
    Npc::WearCtx PlayerWearCtx()
    {
        return { g_armorForm, g_packForm, g_overTorsoForm, g_overLLegForm, g_overRLegForm };
    }

    static std::uint32_t OverFor(const Npc::WearCtx& wear, int slot)
    {
        switch (slot) {
        case 2:
        case 11:
            return wear.overLLeg;
        case 3:
        case 10:
            return wear.overRLeg;
        default:
            return wear.overTorso;
        }
    }

    //============= Position Ladder =============
    LadderTables PlayerTables()
    {
        return { Slots::g_player, Slots::g_slotsPA, nullptr };
    }

    LadderTables NpcTablesFor(Slots::NpcTableSet& set)
    {
        return { set, set.slotsPA, &set };
    }

    Slots::Transform* WeaponAt(const LadderTables& tab, int slot, std::uint32_t weapForm, std::uint32_t ctx)
    {
        if (weapForm && ctx) {
            if (auto wit = tab.set.weaponOverrides.find(weapForm); wit != tab.set.weaponOverrides.end()) {
                if (auto it = wit->second.find({ slot, ctx }); it != wit->second.end()) {
                    return &it->second;
                }
            }
        }
        return nullptr;
    }

    static Slots::Transform* ResolveLadderIn(const LadderTables& tab, int slot,
        std::uint32_t weapForm, const Npc::WearCtx& wear, bool inPA, std::uint32_t paArmorForm)
    {
        if (inPA) {
            if (auto* t = WeaponAt(tab, slot, weapForm, paArmorForm)) {
                return t;
            }
            if (auto* t = WeaponAt(tab, slot, weapForm, Slots::ANY_PA)) {
                return t;
            }
            if (paArmorForm) {
                if (auto ait = tab.set.armorOverrides.find(paArmorForm); ait != tab.set.armorOverrides.end()) {
                    if (auto it = ait->second.find(slot); it != ait->second.end()) {
                        return &it->second;
                    }
                }
            }
            return &tab.slotsPA[slot];
        }
        if (wear.pack && Slots::IsBackSlot(slot)) {
            if (auto* t = WeaponAt(tab, slot, weapForm, wear.pack)) {
                return t;
            }
            if (auto* t = WeaponAt(tab, slot, weapForm, Slots::ANY_PACK)) {
                return t;
            }
            if (auto pit = tab.set.packOverrides.find(wear.pack); pit != tab.set.packOverrides.end()) {
                if (auto it = pit->second.find(slot); it != pit->second.end()) {
                    return &it->second;
                }
            }
            if (auto it = tab.set.packGeneric.find(slot); it != tab.set.packGeneric.end()) {
                return &it->second;
            }
        }
        if (const auto over = OverFor(wear, slot)) {
            if (auto* t = WeaponAt(tab, slot, weapForm, over)) {
                return t;
            }
            if (auto* t = WeaponAt(tab, slot, weapForm, Slots::ANY_OVER_ARMOR)) {
                return t;
            }
            if (auto ait = tab.set.armorOverrides.find(over); ait != tab.set.armorOverrides.end()) {
                if (auto it = ait->second.find(slot); it != ait->second.end()) {
                    return &it->second;
                }
            }
        }
        if (auto* t = WeaponAt(tab, slot, weapForm, wear.armor)) {
            return t;
        }
        if (wear.armor) {
            if (auto* t = WeaponAt(tab, slot, weapForm, Slots::ANY_ARMOR)) {
                return t;
            }
            if (auto ait = tab.set.armorOverrides.find(wear.armor); ait != tab.set.armorOverrides.end()) {
                if (auto it = ait->second.find(slot); it != ait->second.end()) {
                    return &it->second;
                }
            }
        }
        return &tab.Default(slot);
    }

    Slots::Transform* ResolveLadder(int slot, std::uint32_t weapForm,
        const Npc::WearCtx& wear, bool inPA, std::uint32_t paArmorForm)
    {
        return ResolveLadderIn(PlayerTables(), slot, weapForm, wear, inPA, paArmorForm);
    }

    Slots::Transform* ResolveNpcLadder(Slots::NpcTableSet& set, int slot, std::uint32_t weapForm,
        const Npc::WearCtx& wear, bool inPA, std::uint32_t paArmorForm)
    {
        return ResolveLadderIn(NpcTablesFor(set), slot, weapForm, wear, inPA, paArmorForm);
    }

    Slots::Transform* ActiveTransformFor(int slot, std::uint32_t weapForm)
    {
        return ResolveLadder(slot, weapForm, PlayerWearCtx(), false, 0);
    }

    Slots::Transform* ActiveTransform(int slot)
    {
        return ActiveTransformFor(slot, g_state[slot].formID);
    }

    const Slots::Transform* GroupAnchor(int slot)
    {
        if (slot >= Slots::MAX_SLOTS || !Slots::IsCustom(slot)) {
            return nullptr;
        }
        const int v = Slots::GroupVSlot(Slots::CustomOf(slot).group);
        return v >= 0 ? ActiveTransform(v) : nullptr;
    }

    bool GroupHidden(int slot)
    {
        const auto* g = GroupAnchor(slot);
        return g && g->hidden;
    }

    //============= Weapon Category Offsets =============
    // Cosmetic poses per weapon family, layered on top of the slot's own
    // transform. yaw turns about the character's vertical axis, tilt about the
    // left axis (the vertical plane, raising or lowering the muzzle) and roll
    // about the forward axis. The slot bone's axes are mapped onto those
    // directions; only favourite slots 0-8 take offsets, custom slots keep the
    // pose authored for them.
    enum class WeaponKind
    {
        kNone = 0,
        kPistol,
        kMelee,
        kLong
    };

    struct CategoryRot
    {
        float yaw;   // degrees about up
        float tilt;  // degrees about left
        float roll;  // degrees about forward
    };

    static constexpr CategoryRot kCategoryRot[4][9] = {
        {},  // no weapon
        // pistols (barrel +Y, top +Z like every weapon): 1-5 lie across the
        // upper back. 6-7 drop the barrel straight down at the small of the
        // back (the base pose already runs the barrel across the back, so a
        // quarter tilt about the side axis aims it at the ground); the roll
        // then swings the grip out sideways, to the right on slot 6 and to the
        // left on slot 7. 8-9 hang from the belt: barrel down, grip turned
        // towards the back.
        { { 0, 180, 180 }, { 0, 180, 180 }, { 0, 180, 180 }, { 0, 180, 180 }, { 0, 180, 180 },
          { -90, 0, 90 }, { 90, 0, -90 }, { 90, 0, 90 }, { 90, 0, 90 } },
        // melee: blades are authored along the model's +Z (the base pose aimed
        // them straight out of the back), so a quarter turn about the model X
        // axis drops them vertically against the back: 1-5 tip down, 6 to the
        // left, 7 to the right, 8-9 (hips) the same drop next to each other.
        { { 90, 0, 0 }, { 90, 0, 0 }, { 90, 0, 0 }, { 90, 0, 0 }, { 90, 0, 0 },
          { -90, 0, 0 }, { 90, 0, 0 }, { -90, 0, 0 }, { -90, 0, 0 } },
        // long guns: 1-5 spun 180 degrees about the bore (the vertical axis on
        // the back), 6-7 lie on their side across the lower back with the grip
        // pointing down, 8-9 hang from the belt barrel-down with the grip
        // turned back like the pistols.
        { { 0, 0, 180 }, { 0, 0, 180 }, { 0, 0, 180 }, { 0, 0, 180 }, { 0, 0, 180 },
          { 0, 0, 90 }, { 0, 0, 90 }, { 90, 0, 90 }, { 90, 0, 90 } },
    };

    static WeaponKind KindOfWeapon(RE::TESObjectWEAP* a_weap)
    {
        if (!a_weap) {
            return WeaponKind::kNone;
        }
        const auto has = [a_weap](const char* a_kw) { return a_weap->HasKeywordString(a_kw); };
        if (has("WeaponTypePistol")) {
            return WeaponKind::kPistol;
        }
        if (has("WeaponTypeMelee2H") || has("WeaponTypeMelee1H") ||
            has("WeaponTypeMelee") || has("WeaponTypeKnife")) {
            return WeaponKind::kMelee;
        }
        return WeaponKind::kLong;
    }

    static WeaponKind KindOfForm(std::uint32_t a_formID)
    {
        if (!a_formID) {
            return WeaponKind::kNone;
        }
        auto* form = RE::TESForm::LookupByID(a_formID);
        return KindOfWeapon(form ? form->As<RE::TESObjectWEAP>() : nullptr);
    }

    static RE::NiMatrix3 EulerRot(float a_yaw, float a_tilt, float a_roll, std::string_view a_bone)
    {
        constexpr float kDeg = 3.14159265f / 180.0f;
        // Chest: +X up, +Y forward, +Z left. Hips: +X down, +Y backward.
        const bool  hips = a_bone == "C_Hips";
        const float yaw  = a_yaw * kDeg * (hips ? -1.0f : 1.0f);
        const float tilt = a_tilt * kDeg;
        const float roll = a_roll * kDeg * (hips ? -1.0f : 1.0f);
        return SFEngine::EulerXYZ(yaw, 0.0f, 0.0f) * SFEngine::EulerXYZ(0.0f, 0.0f, tilt) *
               SFEngine::EulerXYZ(0.0f, roll, 0.0f);
    }

    static bool IsHeavyForm(std::uint32_t a_formID);

    static RE::NiMatrix3 CategoryRotation(int a_slot, std::uint32_t a_formID, std::string_view a_bone)
    {
        // Only the nine favourite wheel poses have category entries; the
        // extra belt/ankle slots keep the pose authored in their INI section.
        constexpr int kCategorySlots = static_cast<int>(std::size(kCategoryRot[0]));
        if (a_slot < 0 || a_slot >= kCategorySlots) {
            return RE::NiMatrix3::IDENTITY;
        }
        const auto kind = KindOfForm(a_formID);
        if (kind == WeaponKind::kNone) {
            return RE::NiMatrix3::IDENTITY;
        }
        const auto& r = kCategoryRot[static_cast<int>(kind)][a_slot];
        // Heavy guns on the lower-back pair hang vertically with the barrel
        // pointing down, like the belt long guns, instead of lying sideways.
        if (kind == WeaponKind::kLong && (a_slot == 5 || a_slot == 6) && IsHeavyForm(a_formID)) {
            return EulerRot(0.0f, 90.0f, 0.0f, a_bone);
        }
        if (r.yaw == 0.0f && r.tilt == 0.0f && r.roll == 0.0f) {
            return RE::NiMatrix3::IDENTITY;
        }
        return EulerRot(r.yaw, r.tilt, r.roll, a_bone);
    }

    static bool IsShotgunForm(std::uint32_t a_formID)
    {
        auto* form = RE::TESForm::LookupByID(a_formID);
        auto* weap = form ? form->As<RE::TESObjectWEAP>() : nullptr;
        return weap && weap->HasKeywordString("WeaponTypeShotgun");
    }

    static bool IsHeavyForm(std::uint32_t a_formID)
    {
        auto* form = RE::TESForm::LookupByID(a_formID);
        auto* weap = form ? form->As<RE::TESObjectWEAP>() : nullptr;
        return weap && (weap->HasKeywordString("WeaponTypeHeavyGun") ||
                        weap->HasKeywordString("WeaponTypeHeavy") ||
                        weap->HasKeywordString("WeaponTypeLauncher") ||
                        weap->HasKeywordString("WeaponTypeMinigun"));
    }

    // Per-family offsets layered on the slot's base transform. The offset is
    // in bone space, so it applies after the group rotation: chest +X is up
    // and +Z is left; hips +X is down, +Y is backward and +Z is left.
    static RE::NiPoint3 CategoryOffset(int a_slot, std::uint32_t a_formID, bool a_pack)
    {
        const auto kind    = KindOfForm(a_formID);
        const bool heavy   = IsHeavyForm(a_formID);
        const bool shotgun = IsShotgunForm(a_formID);
        // Rack depth on the chest (+Y is forward, so positive is towards the
        // body): rifles still pressed into the back after the rack moved out,
        // while the other families ended up floating behind it. The backpack
        // tables already clear the pack, so no extra depth is added there.
        const float rackDepth =
            a_pack ? 0.0f : (kind == WeaponKind::kLong && !heavy && !shotgun) ? -0.03f : 0.03f;
        // The lower-back pair was left hanging off the body; bring every
        // family except the bulky heavies back towards it.
        const float lowDepth = (a_pack || heavy) ? 0.0f : 0.04f;
        if (kind == WeaponKind::kLong && a_slot >= 0 && a_slot < 5) {
            static constexpr float kRifleLift[5] = { 0.07f, 0.09f, 0.14f, 0.19f, 0.24f };
            // A shotgun receiver sits higher up its model, so the rifle lift
            // put the whole gun above the shoulders. It hangs lower instead.
            static constexpr float kShotgunLift[5] = { -0.05f, -0.03f, 0.02f, 0.07f, 0.12f };
            // Heavy receivers are bulkier still and ride higher on the back,
            // so they need a lower rack than the rifles.
            static constexpr float kHeavyLift[5] = { -0.12f, -0.09f, -0.05f, 0.00f, 0.05f };
            const auto& lift = heavy   ? kHeavyLift
                               : shotgun ? kShotgunLift
                                         : kRifleLift;
            return RE::NiPoint3{ lift[a_slot], rackDepth, 0.0f };
        }
        // Blades hung with their guards around the middle of the back; the
        // rack needs them a good hand's width higher so the hilts clear the
        // shoulder blades while the tips still reach the waist. They ride on
        // the pack's face, so they need less clearance than the rifles.
        if (kind == WeaponKind::kMelee && a_slot >= 0 && a_slot < 5) {
            return RE::NiPoint3{ 0.28f, a_pack ? 0.06f : 0.05f, 0.0f };
        }
        // The upper rack pistols sat too low for the slide to reach the back;
        // the chest's +X points up.
        if (kind == WeaponKind::kPistol && a_slot >= 0 && a_slot < 5) {
            return RE::NiPoint3{ 0.08f, rackDepth, 0.0f };
        }
        // Lower back pair: one pistol each side of the spine with the grip
        // turned outward, so the handles clear each other (chest +Z is left).
        if (kind == WeaponKind::kPistol && a_slot == 5) {
            return RE::NiPoint3{ -0.02f, 0.025f, -0.10f };
        }
        if (kind == WeaponKind::kPistol && a_slot == 6) {
            return RE::NiPoint3{ -0.02f, 0.025f, 0.10f };
        }
        // Blades on the lower-back pair follow the same pull towards the body.
        if (kind == WeaponKind::kMelee && (a_slot == 5 || a_slot == 6)) {
            return RE::NiPoint3{ 0.0f, lowDepth, 0.0f };
        }
        // Heavy guns on the lower-back pair hang vertically with the barrels
        // pointing down (CategoryRotation) and sit close to the spine on
        // either side: the chest +Z is left, so slot 6 sits left, slot 7 right.
        if (heavy && a_slot == 5) {
            return RE::NiPoint3{ 0.00f, 0.0f, 0.05f };
        }
        if (heavy && a_slot == 6) {
            return RE::NiPoint3{ 0.06f, 0.0f, -0.05f };
        }
        // Two horizontal long guns stacked over the lower back: the upper one
        // moves towards the middle of the back, the lower one to the waist, so
        // the two clear each other by a gun's height. The barrel points to
        // the character's left, so both shift right (chest +Z is left) to
        // pull the gun off the shoulder edge and onto the middle of the back.
        if (kind == WeaponKind::kLong && a_slot == 5) {
            return RE::NiPoint3{ 0.10f, lowDepth, -0.16f };
        }
        if (kind == WeaponKind::kLong && a_slot == 6) {
            return RE::NiPoint3{ -0.06f, lowDepth, -0.16f };
        }
        // Belt: pistols and blades start well down the thigh, so a negative
        // hips +X lifts the anchor to the waistband. The second pistol hangs
        // lower on the thigh; the old push backwards (hips +Y) left it
        // floating behind the leg.
        if (kind == WeaponKind::kPistol && a_slot == 7) {
            return RE::NiPoint3{ -0.16f, 0.0f, 0.0f };
        }
        // The second belt pistol sits low on a wider part of the hip; pull it
        // off the body (hips +Z is left, the holster is on the right).
        if (kind == WeaponKind::kPistol && a_slot == 8) {
            return RE::NiPoint3{ -0.02f, 0.0f, -0.03f };
        }
        // Blades share the belt anchor and stack one under the other: hips +X
        // is down, so the second drops below the first instead of moving back.
        // The gap stays around a gun's height; the previous spacing pulled
        // the pair apart far enough to read as two unrelated blades.
        if (kind == WeaponKind::kMelee && a_slot == 7) {
            return RE::NiPoint3{ -0.10f, 0.0f, -0.02f };
        }
        if (kind == WeaponKind::kMelee && a_slot == 8) {
            return RE::NiPoint3{ -0.02f, 0.0f, 0.02f };
        }
        // Long guns ride higher on the belt than the holsters (hips +X is
        // down) and split: slot 9 stays at the hip, slot 10 moves back and
        // towards the spine so both barrels show.
        if (kind == WeaponKind::kLong && a_slot == 7) {
            return RE::NiPoint3{ -0.08f, 0.02f, -0.05f };
        }
        // Heavies on the belt sat in the middle of the thigh and behind it;
        // move them off the leg (hips +Z is left, the holster is on the right)
        // and forward of it (hips +Y is backward).
        if (heavy && a_slot == 8) {
            return RE::NiPoint3{ -0.10f, 0.02f, -0.10f };
        }
        // Rifles on the belt shared the leg's centre: push them outwards clear
        // of the thigh, a little forward so the stock does not cross it.
        if (kind == WeaponKind::kLong && a_slot == 8) {
            return RE::NiPoint3{ -0.12f, 0.06f, -0.06f };
        }
        return RE::NiPoint3{ 0.0f, 0.0f, 0.0f };
    }

    static void ApplyTransformsEx(RE::NiAVObject* obj, const Slots::Transform* group,
        const Slots::Transform& m, const RE::NiMatrix3& extra,
        const RE::NiPoint3& off = RE::NiPoint3{ 0.0f, 0.0f, 0.0f })
    {
        const RE::NiMatrix3 mrot = extra * SFEngine::EulerXYZ(m.rx, m.ry, m.rz);
        if (!group) {
            obj->local.translate = RE::NiPoint3{ m.px, m.py, m.pz } + off;
            obj->local.rotate = mrot;
            obj->local.scale = m.scale;
            return;
        }
        const RE::NiMatrix3 grot = SFEngine::EulerXYZ(group->rx, group->ry, group->rz);
        const RE::NiPoint3 rel{ m.px * group->scale, m.py * group->scale, m.pz * group->scale };
        obj->local.translate = RE::NiPoint3{ group->px, group->py, group->pz } + grot * rel + off;
        obj->local.rotate = grot * mrot;
        obj->local.scale = group->scale * m.scale;
    }

    void ApplyTransforms(RE::NiAVObject* obj, const Slots::Transform* group, const Slots::Transform& m)
    {
        ApplyTransformsEx(obj, group, m, RE::NiMatrix3::IDENTITY);
    }

    static void ApplySlotTransforms(RE::NiAVObject* obj, int slot, std::uint32_t formID,
        const Slots::Transform* group, const Slots::Transform& m)
    {
        const bool pack = g_packForm != 0 && Slots::IsBackSlot(slot);
        ApplyTransformsEx(obj, group, m,
            CategoryRotation(slot, formID, slot >= 0 && slot < Slots::MAX_SLOTS ? Slots::g_slots[slot].bone : ""),
            CategoryOffset(slot, formID, pack));
    }

    std::string SlotNodeName(int slot)
    {
        return std::format("HG_Slot{}", slot);
    }

    //============= Scheduler =============
    void Schedule(std::function<void()> fn, int delayMs)
    {
        static bool workerStarted = [] {
            std::thread([] {
                std::unique_lock lock(g_schedMutex);
                for (;;) {
                    if (g_schedQueue.empty()) {
                        g_schedCv.wait(lock);
                        continue;
                    }
                    auto next = std::min_element(g_schedQueue.begin(), g_schedQueue.end(),
                        [](const Delayed& a, const Delayed& b) { return a.due < b.due; });
                    if (std::chrono::steady_clock::now() < next->due) {
                        g_schedCv.wait_until(lock, next->due);
                        continue;
                    }
                    auto fn = std::move(next->fn);
                    g_schedQueue.erase(next);
                    lock.unlock();
                    if (const auto* task = SFSE::GetTaskInterface(); task) {
                        task->AddTask(std::move(fn));
                    }
                    lock.lock();
                }
            }).detach();
            return true;
        }();
        (void)workerStarted;

        std::lock_guard lock(g_schedMutex);
        g_schedQueue.push_back({ std::chrono::steady_clock::now() + std::chrono::milliseconds(delayMs),
            std::move(fn) });
        g_schedCv.notify_one();
    }

    void RequestReconcile(int delayMs)
    {
        Schedule([] { g_dirty.store(true); }, delayMs);
    }

    //============= Attach / Retire =============
    static void ResetSlotState(int slot)
    {
        g_state[slot].parts.clear();
        g_state[slot].node.reset();
        g_state[slot].formID = 0;
        g_state[slot].objectFormID = 0;
        g_state[slot].partHash = 0;
        g_state[slot].placementRev = 0;
        g_state[slot].equipped = false;
        g_state[slot].weapon = false;
        g_state[slot].assembled = false;
        g_state[slot].partFailures = 0;
        g_state[slot].partRetries = 0;
        g_state[slot].partFailPaths.clear();
        g_state[slot].partPaths.clear();
        g_state[slot].stowed = false;
        g_state[slot].restoreAttempts = 0;
    }

    // Grafted OMOD models come from the shared model-DB cache. A template that
    // is parented under another actor's clone cannot be cloned again, so the
    // game would end up without a model in the hands. Detaching the parts (and
    // keeping the references) frees the templates for the engine's own build
    // without paying for a reload later.
    static void DetachParts(RE::NiAVObject* a_clone, std::vector<RE::NiPointer<RE::NiAVObject>>& a_parts)
    {
        auto* cloneNode = a_clone ? a_clone->GetAsNiNode() : nullptr;
        for (auto& part : a_parts) {
            if (part && part->parent && part->parent == cloneNode) {
                SceneGraph::Detach(part.get());
            }
        }
    }

    static void ReleaseParts(RE::NiAVObject* a_clone, std::vector<RE::NiPointer<RE::NiAVObject>>& a_parts)
    {
        DetachParts(a_clone, a_parts);
        a_parts.clear();
    }

    static void AdoptRelease();

    static bool StowSlot(int slot)
    {
        auto& st = g_state[slot];
        if (!st.node || st.stowed) {
            return false;
        }
        // Order matters: the parts must leave our clone before the clone is
        // dropped out of the skeleton, otherwise they stay parented to a node
        // the engine cannot hand to its own weapon.
        DetachParts(st.node.get(), st.parts);
        if (st.node->parent) {
            SceneGraph::Detach(st.node.get());
        }
        st.stowed = true;
        VF_VLOG("slot {}: stowed for engine weapon build ({} part(s) released)", slot, st.parts.size());
        return true;
    }

    enum class RestoreResult
    {
        kOk,
        kRetry,
        kRebuild
    };

    // Reassembles a stowed display from its cached nodes. kRebuild means the
    // engine took one of the parts into its own tree; kRetry means the actor
    // tree is momentarily unusable (camera swap) and the cache is still good.
    static RestoreResult RestoreSlot(int slot)
    {
        auto& st = g_state[slot];
        if (!st.node || !st.stowed) {
            return RestoreResult::kOk;
        }
        auto* root = SFEngine::Player3D();
        // The actor root can carry the camera's own rig with the same bone
        // names; restoring into that one leaves the display invisible on the
        // body (and dragging with the view). Resolve the rig that owns the
        // 'Weapon' node, exactly like the initial build does.
        auto* bone = root ? SFEngine::FindSkeletonNode(root, Slots::g_slots[slot].bone) : nullptr;
        auto* parent = bone ? bone->GetAsNiNode() : nullptr;
        auto* cloneNode = st.node->GetAsNiNode();
        if (!parent || !cloneNode) {
            return RestoreResult::kRetry;
        }
        for (auto& part : st.parts) {
            if (!part) {
                continue;
            }
            if (part->parent) {
                if (part->parent == cloneNode) {
                    continue;  // already reattached by a previous attempt
                }
                VF_VLOG("slot {}: part {:p} claimed by the engine; rebuild needed", slot,
                    static_cast<void*>(part.get()));
                return RestoreResult::kRebuild;
            }
            if (!SceneGraph::Attach(cloneNode, part.get())) {
                return RestoreResult::kRebuild;
            }
        }
        ApplySlotTransforms(st.node.get(), slot, st.formID, GroupAnchor(slot), *ActiveTransform(slot));
        if (!SceneGraph::Attach(parent, st.node.get())) {
            return RestoreResult::kRetry;
        }
        st.stowed = false;
        st.restoreAttempts = 0;
        UpdateVisibility(slot);
        VF_VLOG("slot {}: restored {:08X} ({} part(s))", slot, st.formID, st.parts.size());
        return RestoreResult::kOk;
    }

    static bool AnyStowedWeapon()
    {
        for (int i = 0; i < MAX_SLOTS; ++i) {
            if (!g_state[i].stowed) {
                continue;
            }
            // The drawn weapon stays stowed for as long as it is in the hand;
            // that is its normal state, not a build window.
            if (g_state[i].equipped && g_playerWeaponDrawn) {
                continue;
            }
            return true;
        }
        return false;
    }

    // The display the engine actually took. The same weapon may sit on two
    // favourite slots; only the wheel entry it was drawn from carries the
    // equipped flag, so that slot wins over a form match (which would also
    // match its duplicate).
    static const SlotState* DrawnDisplay(std::uint32_t a_drawnForm)
    {
        const SlotState* equippedMatch = nullptr;
        const SlotState* formMatch     = nullptr;
        for (int i = 0; i < MAX_SLOTS; ++i) {
            const auto& st = g_state[i];
            if (!st.weapon) {
                continue;
            }
            // The form the engine has in hand wins. A stale equipped flag on
            // another weapon used to hide the wrong slot (a sheathed pistol
            // stayed invisible while a blade was out).
            if (a_drawnForm && st.formID == a_drawnForm) {
                if (!formMatch) {
                    formMatch = &st;
                }
                if (st.equipped) {
                    return &st;
                }
            }
            if (!equippedMatch && st.equipped) {
                equippedMatch = &st;
            }
        }
        return formMatch ? formMatch : equippedMatch;
    }

    static bool IsDisplayOwnedByDrawn(const SlotState& a_state, const SlotState* a_drawnDisplay,
        std::uint32_t a_drawnForm)
    {
        if (&a_state == a_drawnDisplay) {
            return true;
        }
        if (a_drawnDisplay) {
            return false;
        }
        // Without a resolved slot fall back to the equipped flag, but only for
        // the form the engine has in hand: a stale equipped flag on another
        // weapon must not keep its graph hidden forever.
        return a_state.equipped && (a_drawnForm == 0 || a_state.formID == a_drawnForm);
    }

    // True when a display mounts any OMOD part model the drawn weapon's build
    // uses; such a display must stay out of the tree while the weapon is out.
    static bool SharesDrawnParts(const SlotState& a_state, const std::vector<std::string>& a_needed)
    {
        if (a_needed.empty()) {
            return false;
        }
        for (const auto& mine : a_state.partPaths) {
            if (std::find(a_needed.begin(), a_needed.end(), mine) != a_needed.end()) {
                return true;
            }
        }
        return false;
    }

    // Every display leaves the tree for a draw. The engine builds the held
    // model from the same model-DB templates the displays graft, and while a
    // grafted template is parented under our clone the engine's own load
    // refuses it — the hand ends up a stub or never appears at all. This was
    // verified with partial stows: rifles from most slots simply did not reach
    // the hand. The caches come back with RestoreWeaponSlots.
    static void StowContendingSlots()
    {
        std::lock_guard                  lock(g_tablesMutex);
        const auto                       drawnForm    = g_equippedForm.load();
        const SlotState*                 drawnDisplay = DrawnDisplay(drawnForm);
        const bool                       unknownDrawn = !drawnDisplay && drawnForm != 0;
        // All displays leave the tree for a draw: the engine's hand build
        // mounts the same model-DB templates the clones graft, and any clone
        // still attached keeps them busy (emptying the hand or leaving the
        // graph in pieces). This is the configuration that kept draws and
        // restores consistent.
        (void)drawnDisplay;
        (void)unknownDrawn;
        int stowed = 0;
        for (int i = 0; i < MAX_SLOTS; ++i) {
            auto& st = g_state[i];
            if (!st.weapon || !st.node) {
                continue;
            }
            if (StowSlot(i)) {
                ++stowed;
            }
        }
        if (stowed) {
            VF_VLOG("stowed {} display(s) for the held weapon's build", stowed);
        }
        // The engine is about to take its holstered model into the hand; hand
        // the borrowed node back to its mount first.
        AdoptRelease();
    }

    void StowWeaponSlots()
    {
        std::lock_guard lock(g_tablesMutex);
        int           stowed = 0;
        for (int i = 0; i < MAX_SLOTS; ++i) {
            if (g_state[i].weapon && StowSlot(i)) {
                ++stowed;
            }
        }
        if (stowed) {
            VF_VLOG("stowed {} weapon display(s) for the engine's weapon build", stowed);
        }
    }

    // The refusal that leaves OMOD parts out (hand weapon mount, stream-in)
    // is gone after a menu or equip transition, so those parts get a fresh
    // budget instead of staying incomplete for the rest of the session.
    static void RefreshPartRetries()
    {
        std::lock_guard lock(g_tablesMutex);
        for (int i = 0; i < MAX_SLOTS; ++i) {
            if (g_state[i].partFailures > 0) {
                g_state[i].partRetries = 0;
            }
        }
    }

    static void RestoreOneSlot(int slot);
    static void RetireSlot(RE::NiAVObject* root, int slot);
    static void AdoptRelease();

    // One restore task per slot: several restores get scheduled per draw
    // (key release, holster transition, stray-restore safety) and the copies
    // otherwise stack up doing the same work.
    static bool g_restoreQueued[Slots::MAX_INDEX]{};

    // Restores every stowed display through its own task: each slot comes back
    // as soon as its own restore succeeds, without waiting for the slowest
    // one, and a slot that needs a retry does not hold up the others.
    void RestoreWeaponSlots()
    {
        std::lock_guard lock(g_tablesMutex);
        // A build of the held weapon is pending or under way: putting a cached
        // display back now would take the shared templates the game needs.
        if (WeaponBuildWindowActive()) {
            Schedule(RestoreWeaponSlots, 400);
            return;
        }
        // Menus that preview weapons equip them while open; restoring the
        // templates then would break the preview build.
        if (MenuCaptured()) {
            Schedule(RestoreWeaponSlots, 400);
            return;
        }
        // The draw key is down: the engine is (about to) build the held weapon
        // and must find the shared templates free. The release schedules the
        // restore.
        if (g_drawKeyDown) {
            return;
        }
        // The engine can still be mounting the held weapon's parts after the
        // polled window closed; restoring a display now would take a template
        // back and the hand would end up disassembled.
        if (DrawSettling()) {
            Schedule(RestoreWeaponSlots, 400);
            return;
        }
        // A draw attempt whose hand model has not appeared yet may still be
        // building (aim draws animate first); restoring displays now hands the
        // engine back the very templates it is about to mount, leaving the
        // hand empty while the vanilla holstered copy stays at the thigh.
        {
            const long long intentAt = g_drawIntentMs.load();
            if (g_equippedForm.load() != 0 && !g_drawModelSeen.load() && intentAt != 0 &&
                NowMs() - intentAt < 4000) {
                Schedule(RestoreWeaponSlots, 300);
                return;
            }
        }
        // In first person the body is not drawn and the game owns the weapon
        // templates; keep the displays stowed until the camera returns.
        if (IsFirstPerson() && !g_modFirstPerson.load()) {
            Schedule(RestoreWeaponSlots, 300);
            return;
        }
        int delay = 0;
        int count = 0;
        for (int i = 0; i < MAX_SLOTS; ++i) {
            if (!g_state[i].stowed || g_restoreQueued[i]) {
                continue;
            }
            g_restoreQueued[i] = true;
            Schedule([i] { RestoreOneSlot(i); }, delay);
            delay += 60;  // stagger the part loads across a few frames
            ++count;
        }
        if (count) {
            VF_VLOG("restoring {} display(s)", count);
        }
    }

    static void RestoreOneSlot(int slot)
    {
        std::lock_guard lock(g_tablesMutex);
        if (slot < 0 || slot >= MAX_SLOTS) {
            return;
        }
        g_restoreQueued[slot] = false;
        auto& st               = g_state[slot];
        if (!st.stowed) {
            return;
        }
        const auto retryLater = [slot](int a_ms) {
            g_restoreQueued[slot] = true;
            Schedule([slot] { RestoreOneSlot(slot); }, a_ms);
        };
        if (WeaponBuildWindowActive() || MenuCaptured() || g_drawKeyDown || DrawSettling()) {
            retryLater(400);
            return;
        }
        // The tick flag lags a draw and the tree may be rebuilt right after
        // one, so ask the live tree before putting back a display that shares
        // the hand weapon's templates.
        const bool drawnNow = SFEngine::HeldWeaponModelPresent(false) || g_playerWeaponDrawn;
        if (drawnNow) {
            const SlotState* drawnDisplay = DrawnDisplay(g_equippedForm.load());
            const std::vector<std::string> drawnParts =
                drawnDisplay ? drawnDisplay->partPaths : std::vector<std::string>{};
            // The detector can hold "drawn" wrongly (a vanilla holstered
            // copy parked near the hand). Give the skip a few chances, then
            // restore anyway rather than leaving the slot empty forever.
            constexpr int kMaxOwnedSkips = 3;
            if ((IsDisplayOwnedByDrawn(st, drawnDisplay, g_equippedForm.load()) ||
                    SharesDrawnParts(st, drawnParts)) &&
                ++st.restoreAttempts < kMaxOwnedSkips) {
                retryLater(1500);
                return;
            }
            if (st.restoreAttempts >= kMaxOwnedSkips) {
                VF_VLOG("slot {}: restoring past a stuck drawn flag", slot);
            }
        }
        if (IsFirstPerson() && !g_modFirstPerson.load()) {
            retryLater(300);
            return;
        }
        switch (RestoreSlot(slot)) {
        case RestoreResult::kOk:
            g_dirty.store(true);
            break;
        case RestoreResult::kRetry:
            if (++st.restoreAttempts >= 3) {
                RetireSlot(SFEngine::Player3D(), slot);
                RequestReconcile(400);
            } else {
                retryLater(300);
            }
            break;
        case RestoreResult::kRebuild:
            RetireSlot(SFEngine::Player3D(), slot);
            RequestReconcile(400);
            break;
        }
    }

    static void RetireSlot(RE::NiAVObject* root, int slot)
    {
        // Prefer the node reachable from the live root. After a camera swap the
        // clone still hangs in the other actor tree, and leaving it parented
        // keeps the shared model-DB templates busy so the game cannot build
        // its own weapon. Detach through the clone's own parent instead;
        // SceneGraph::Detach is SEH-guarded, so a freed parent only fails.
        auto* tracked = g_state[slot].node.get();
        auto* node = root ? SFEngine::FindNode(root, SlotNodeName(slot)) : nullptr;
        if (!node) {
            node = tracked;
        }
        ReleaseParts(tracked, g_state[slot].parts);
        bool detached = true;
        if (node) {
            detached = SceneGraph::Detach(node);
            if (!detached) {
                SFEngine::Show(node, false);
            }
        }
        // A duplicate left by an earlier attach would keep the same shared
        // templates busy even after the tracked clone is gone.
        if (tracked && tracked != node && !SceneGraph::Detach(tracked)) {
            SFEngine::Show(tracked, false);
        }
        if (node) {
            VF_VLOG("slot {}: retired {:p} (tracked {:p}, detach {})", slot,
                static_cast<void*>(node), static_cast<void*>(tracked), detached);
        }
        ResetSlotState(slot);
    }

    void RetireAll()
    {
        std::lock_guard lock(g_tablesMutex);
        auto* root = SFEngine::Player3D();
        for (int i = 0; i < MAX_SLOTS; ++i) {
            RetireSlot(root, i);
        }
    }

    // A modular gun's parts come from the shared model-DB templates. While a
    // clone keeps them parented the game cannot build its own copy, so an
    // equipped weapon ends up with no model in hand. The displays are stowed
    // (cached nodes dismantled, not destroyed) for the short build window and
    // reassembled afterwards, which keeps menus free of NIF reloads.
    static bool IsFirstPerson()
    {
        auto* camera = RE::PlayerCamera::GetSingleton();
        return camera && camera->IsInFirstPerson();
    }

    static void UpdateVisibility(int slot)
    {
        auto* node = g_state[slot].node.get();
        if (!node) {
            return;
        }
        const auto* tr = ActiveTransform(slot);
        bool visible = true;
        if (!tr || tr->hidden || GroupHidden(slot)) {
            visible = false;
        }
        if (g_hideAll || (Slots::g_hideWhenNoBodyArmor && g_noBodyArmor)) {
            visible = false;
        }
        if (!(IsFirstPerson() ? g_modFirstPerson.load() : g_modThirdPerson.load())) {
            visible = false;
        }
        // The weapon in the hand keeps its display hidden even when the
        // favourite mapping has already moved the slot elsewhere. A duplicate
        // of the same weapon on another slot stays visible: only the entry it
        // was drawn from owns the hand model.
        const bool drawnForm = g_playerWeaponDrawn &&
                               DrawnDisplay(g_equippedForm.load()) == &g_state[slot];
        if (drawnForm) {
            visible = false;
        }
        // Visibility is refreshed every tick and after every transition; a log
        // line per call dwarfed the real events and cost frame time. Only the
        // change is worth a line.
        static bool known[Slots::MAX_INDEX]{};
        if (!known[slot] || known[slot] != visible) {
            known[slot] = visible;
            if (!visible) {
                VF_VLOG("slot {}: hidden (transform={} group={} hideAll={} noBody={} fp={} drawn={})",
                    slot, tr != nullptr, GroupHidden(slot), g_hideAll, g_noBodyArmor, IsFirstPerson(),
                    drawnForm);
            }
        }
        SFEngine::Show(node, visible);
    }

    void UpdateVisibilityAll()
    {
        std::lock_guard lock(g_tablesMutex);
        for (int i = 0; i < MAX_SLOTS; ++i) {
            if (g_state[i].node) {
                UpdateVisibility(i);
            }
        }
    }

    void ReapplySlotTransform(int slot)
    {
        std::lock_guard lock(g_tablesMutex);
        auto* root = SFEngine::Player3D();
        auto* node = root ? SFEngine::FindNode(root, SlotNodeName(slot)) : nullptr;
        if (node) {
            ApplySlotTransforms(node, slot, g_state[slot].formID, GroupAnchor(slot), *ActiveTransform(slot));
        }
    }

    // Per (slot, form) count of display builds held back because part models
    // were unavailable. Bounded, so a permanently refused part (a duplicate
    // weapon holding the shared nodes) still ends up as a visible stub.
    static std::map<long long, int> g_attachDeferrals;

    static long long DeferralKey(int a_slot, std::uint32_t a_formID)
    {
        return (static_cast<long long>(a_slot) << 32) | a_formID;
    }

    static bool AttachSlot(RE::NiAVObject* root, int slot, const Want& want)
    {
        const char* path = SFEngine::ModelPath(want.object);
        if (!path || !*path) {
            VF_VLOG("slot {}: object {:08X} has no model", slot, want.object->GetFormID());
            return false;
        }

        const auto& def = Slots::g_slots[slot];
        auto*       bone = SFEngine::FindSkeletonNode(root, def.bone);
        if (!bone) {
            logger::warn("slot {}: bone '{}' not found", slot, def.bone);
            return false;
        }
        auto* parent = bone->GetAsNiNode();
        if (!parent) {
            logger::warn("slot {}: bone '{}' is not a node", slot, def.bone);
            return false;
        }

        RE::NiPointer<RE::NiAVObject>              model;
        int                                        parts = 0;
        bool                                       assembled = false;
        int                                        failedParts = 0;
        int                                        busyParts = 0;
        std::vector<std::string>                   failPaths;
        std::vector<RE::NiPointer<RE::NiAVObject>> attachedParts;
        if (!SFEngine::CloneModelEx(want.object, want.instanceData, want.extra, model, &parts,
                &attachedParts, &assembled, &failedParts, &failPaths, &busyParts)) {
            logger::warn("slot {}: model '{}' could not be created", slot, path);
            RequestReconcile(500);
            return false;
        }
        // A modular display is the receiver stub plus this instance's OMOD
        // parts. When a part model cannot be mounted right now (already held
        // by another display, mounted on the game's own model of the weapon,
        // or still streaming) the stub alone reads as the weapon split in two:
        // half on the slot, the rest wherever the other copy sits. Keep the
        // slot empty and let the part probe rebuild the display once every
        // part loads; a handful of refusals may be permanent (duplicate
        // weapons share their parts), so the stub is the last resort.
        // Wait only when nothing at all could be mounted: the empty stub is
        // invisible, so an empty slot is no worse and the probe can still
        // produce the full display. A partial assembly is shown immediately —
        // the equipped weapon's parts stay mounted on the player's own model,
        // and a second weapon of the same family (two shotguns sharing shell
        // and barrel models) permanently sees its twin holding those nodes.
        // Part models that are merely busy are never retried; real load
        // failures are, so the display completes when the streamer lets go.
        // Nothing loadable means the slot would show an invisible stub; that
        // helps nobody. Keep the slot empty and let the probe rebuild it once
        // the game frees the models (an NPC carrying the same weapon, or the
        // player's own holstered/hand model). The attempt log is throttled so
        // a long refusal does not flood the log.
        // Applies to the equipped weapon as well: its parts are mounted on the
        // player's own model, so an immediate build can only produce an
        // invisible stub. Empty is honest; the probe rebuilds the slot once
        // the model is free (after unequipping or when the engine rebuilds).
        const bool nothingToShow =
            !assembled && attachedParts.empty() && (failedParts > 0 || busyParts > 0);
        if (nothingToShow) {
            const long long key = DeferralKey(slot, want.object->GetFormID());
            int&            tries = g_attachDeferrals[key];
            ++tries;
            ReleaseParts(model.get(), attachedParts);
            g_state[slot].partFailures = failedParts;
            g_state[slot].partFailPaths = std::move(failPaths);
            if (tries == 1 || tries % 10 == 0) {
                VF_VLOG("slot {}: {:08X} display deferred; {} OMOD model(s) unavailable, {} held "
                        "elsewhere (attempt {})",
                    slot, want.object->GetFormID(), failedParts, busyParts, tries);
            }
            Schedule(ProbeFailedParts, 400);
            return false;
        }
        if (!nothingToShow) {
            g_attachDeferrals.erase(DeferralKey(slot, want.object->GetFormID()));
        }
        if (!assembled && busyParts > 0) {
            VF_VLOG("slot {}: {:08X} {} OMOD model(s) held by another display; showing the rest",
                slot, want.object->GetFormID(), busyParts);
        }

        // Keep the clone out of the camera's physics sweep and make sure the
        // load-time cull flags do not leave it invisible. Grafted OMOD models
        // are shared with the game's own weapons and must keep their flags.
        std::vector<RE::NiAVObject*> skipHardening;
        skipHardening.reserve(attachedParts.size());
        for (const auto& part : attachedParts) {
            if (part) {
                skipHardening.push_back(part.get());
            }
        }
        auto clone = SceneGraph::HardenClone(model.get(), skipHardening);

        const std::string name = SlotNodeName(slot);
        model->name = RE::BSFixedString(name.c_str());
        if (Slots::g_verboseLog) {
            // The authored root rotation of the stub must be known before the
            // slot pose replaces it; a non-identity root would tilt the whole
            // assembly, which no part placement can correct.
            SFEngine::LogNodeTransform(model.get(), "slot clone authored");
        }
        ApplySlotTransforms(model.get(), slot, want.object->GetFormID(), GroupAnchor(slot),
            *ActiveTransformFor(slot, want.object->GetFormID()));
        if (Slots::g_verboseLog) {
            SFEngine::LogNodeTransform(bone, "slot bone");
            SFEngine::LogNodeTransform(model.get(), "slot clone");
            // The bone's world matrix rows and the clone's local offset are
            // enough to compute the landing position; the CommonLibSF matrix
            // helpers must not be called (one resolves a missing ID).
            const auto& m = bone->world.rotate;
            VF_VLOG("slot {}: clone local ({:.3f},{:.3f},{:.3f}) bone wrow [{:.3f},{:.3f},{:.3f}][{:.3f},{:.3f},{:.3f}][{:.3f},{:.3f},{:.3f}]",
                slot, model->local.translate.x, model->local.translate.y, model->local.translate.z,
                m.entry[0].x, m.entry[0].y, m.entry[0].z,
                m.entry[1].x, m.entry[1].y, m.entry[1].z,
                m.entry[2].x, m.entry[2].y, m.entry[2].z);
        }
        if (!SceneGraph::Attach(parent, model.get())) {
            logger::warn("slot {}: model '{}' could not be attached to '{}'", slot, path, def.bone);
            ReleaseParts(model.get(), attachedParts);
            RequestReconcile(500);
            return false;
        }

        g_state[slot].parts = std::move(attachedParts);
        g_state[slot].node = std::move(model);
        g_state[slot].formID = want.object->GetFormID();
        g_state[slot].objectFormID = want.object->GetFormID();
        g_state[slot].partHash =
            want.weapon ? SFEngine::WeaponPartHash(want.object, want.extra) : 0;
        g_state[slot].placementRev =
            want.weapon ? SFEngine::PlacementRevision(want.object->GetFormID()) : 0;
        g_state[slot].partPaths =
            want.weapon ? SFEngine::WeaponPartPaths(want.object, want.extra) : std::vector<std::string>{};
        g_state[slot].equipped = want.equipped;
        g_state[slot].weapon = want.weapon;
        g_state[slot].assembled = assembled;
        g_state[slot].partFailures = failedParts;
        g_state[slot].partFailPaths = std::move(failPaths);
        g_attachDeferrals.erase(DeferralKey(slot, want.object->GetFormID()));
        VF_VLOG("slot {}: attached {:08X} '{}' to {} ({} node(s), {} model node(s) [{}], {} part(s), root {} flags 0x{:X}, {} culled, {} collision(s)/{}, {} controller(s), model '{}')",
            slot, want.object->GetFormID(), SFEngine::DisplayName(want.object), def.bone, clone.nodes,
            clone.modelNodes, clone.modelTypes, parts, clone.rootType, clone.rootFlags, clone.culled,
            clone.collisions, clone.modelCollisions, clone.controllers, path);
        if (assembled) {
            VF_VLOG("slot {}: display uses the assembled clone (no shared OMOD templates)", slot);
        } else if (failedParts > 0) {
            VF_VLOG("slot {}: {} OMOD model(s) unavailable; display may be incomplete", slot, failedParts);
        }
        return true;
    }

    // Per-slot build queue: every slot assembles on its own task, staggered so
    // the part loads do not stack into one freeze. A slow or refused slot no
    // longer holds the following ones back; its retries stay with that slot.
    static void BuildSlotTask(int slot);

    static Want g_slotWant[Slots::MAX_INDEX];
    static bool g_slotQueued[Slots::MAX_INDEX]{};
    static int  g_slotBuildDelayMs = 0;

    static void QueueSlotBuild(int slot, const Want& want)
    {
        if (slot < 0 || slot >= Slots::MAX_INDEX) {
            return;
        }
        g_slotWant[slot] = want;
        if (g_slotQueued[slot]) {
            return;
        }
        g_slotQueued[slot] = true;
        const int delay    = g_slotBuildDelayMs;
        g_slotBuildDelayMs = g_slotBuildDelayMs >= 540 ? 0 : g_slotBuildDelayMs + 90;
        Schedule([slot] { BuildSlotTask(slot); }, delay);
    }

    static void BuildSlotTask(int slot)
    {
        std::lock_guard lock(g_tablesMutex);
        if (slot < 0 || slot >= Slots::MAX_INDEX) {
            return;
        }
        if (!g_slotQueued[slot]) {
            return;
        }
        g_slotQueued[slot] = false;
        const Want want = g_slotWant[slot];
        if (!want.object || g_state[slot].node) {
            return;
        }
        const auto retry = [slot](int a_ms) {
            g_slotQueued[slot] = true;
            Schedule([slot] { BuildSlotTask(slot); }, a_ms);
        };
        if (WeaponBuildWindowActive() || MenuCaptured() || g_drawKeyDown || DrawSettling()) {
            retry(300);
            return;
        }
        if (want.weapon && (SFEngine::HeldWeaponModelPresent(false) || g_playerWeaponDrawn)) {
            retry(1800);
            return;
        }
        auto* root = SFEngine::Player3D();
        if (!root) {
            retry(300);
            return;
        }
        if (g_state[slot].formID && g_state[slot].formID != want.object->GetFormID()) {
            RetireSlot(root, slot);
        }
        if (!AttachSlot(root, slot, want)) {
            return;  // the deferral path schedules its own probe
        }
        if (g_state[slot].partFailures > 0 && g_state[slot].partRetries < kPartRetryLimit) {
            Schedule(ProbeFailedParts, PartRetryDelay(g_state[slot].partRetries + 1));
        }
    }

    //============= Reconcile =============
    static void ComputeWearCtx(const std::vector<SFEngine::InventoryEntry>& items)
    {
        g_armorForm = g_packForm = g_overTorsoForm = g_overLLegForm = g_overRLegForm = 0;
        g_noBodyArmor = true;
        const std::uint64_t packMask = Slots::BackpackSlotMask();
        for (const auto& item : items) {
            if (!item.equipped) {
                continue;
            }
            auto* armo = item.object->As<RE::TESObjectARMO>();
            if (!armo) {
                continue;
            }
            // Starfield stores the ARMO biped flags as a 64-bit mask; CommonLibSF
            // exposes only the low dword, so read both halves from that address.
            const std::uint64_t slots =
                *reinterpret_cast<const std::uint64_t*>(&armo->bipedModelData.bipedObjectSlots);
            const bool body = (slots & (Slots::BIPED_BODY | Slots::BIPED_SS_BODY)) != 0;
            if (body) {
                g_noBodyArmor = false;
                if (!g_armorForm) {
                    g_armorForm = armo->GetFormID();
                }
            }
            if (!g_packForm && (slots & packMask) && !body) {
                g_packForm = armo->GetFormID();
            }
        }
    }

    //============= Carry Class =============
    // Long guns and large melee read as slung across the back; pistols and
    // small blades belong at the belt. Starfield tags weapons with
    // WeaponType keywords, so the class comes from the form rather than from
    // the favourite's wheel position.
    enum class Carry
    {
        Short,
        Long
    };

    static Carry CarryOf(RE::TESObjectWEAP* a_weap, std::string* a_detail = nullptr)
    {
        if (!a_weap) {
            return Carry::Short;
        }
        const auto* inst = a_weap->weaponData.get();
        const auto* gen = inst ? inst->WeapDataGeneral : nullptr;
        const std::uint32_t type = gen ? gen->Type : 0xFFFFFFFFu;
        const float weight = gen ? gen->baseWeight : 0.0f;

        // Editor IDs as they appear in Starfield records: rifles, shotguns and
        // the heavy/tool guns (Ripshank) are all long; pistols and one-handed
        // blades stay on the belt.
        const auto has = [a_weap](const char* a_kw) { return a_weap->HasKeywordString(a_kw); };
        Carry    carry = Carry::Short;
        const char* why = "weight";
        if (has("WeaponTypeRifle") || has("WeaponTypeSniper")) {
            carry = Carry::Long; why = "rifle";
        } else if (has("WeaponTypeShotgun")) {
            carry = Carry::Long; why = "shotgun";
        } else if (has("WeaponTypeHeavyGun") || has("WeaponTypeHeavy") || has("WeaponTypeLauncher")) {
            carry = Carry::Long; why = "heavy";
        } else if (has("WeaponTypePistol")) {
            carry = Carry::Short; why = "pistol";
        } else if (has("WeaponTypeMelee2H")) {
            carry = Carry::Long; why = "melee-2h";
        } else if (has("WeaponTypeMelee1H") || has("WeaponTypeMelee") || has("WeaponTypeKnife")) {
            carry = weight >= 2.5f ? Carry::Long : Carry::Short;
            why = carry == Carry::Long ? "melee-heavy-1h" : "melee-1h";
        } else {
            carry = weight >= 2.0f ? Carry::Long : Carry::Short;
        }
        if (a_detail) {
            std::string kws;
            a_weap->ForEachKeyword([&kws](RE::BGSKeyword* a_kw) {
                const char* ed = a_kw ? a_kw->GetFormEditorID() : nullptr;
                if (ed && std::strncmp(ed, "WeaponType", 10) == 0) {
                    if (!kws.empty()) {
                        kws += ',';
                    }
                    kws += ed;
                }
                return RE::BSContainer::ForEachResult::kContinue;
            });
            *a_detail = std::format("{} (type {}, weight {:.2f}, kw [{}])", why, type, weight, kws);
        }
        return carry;
    }

    // The wheel position decides where an item hangs: favourite slots 1-5
    // (wheel 0-4) are the five positions across the upper back, wheel 5-8
    // (favourites 6-9) are the four belt positions. The fallback stays inside
    // the same region so a disabled or remapped slot never throws a pistol
    // onto the back rack.
    static int ChooseFavSlot(const Want* a_want, int a_wheel, bool a_weapon)
    {
        const auto usable = [a_want](int slot) {
            return slot >= 0 && slot < Slots::FAV_SLOTS && Slots::g_slotEnabled[slot] && !a_want[slot].object;
        };
        const int mapped = Slots::SlotOfWheel(a_wheel);
        if (!a_weapon) {
            return usable(mapped) ? mapped : -1;
        }
        const int lo = a_wheel <= 4 ? 0 : 5;
        const int hi = a_wheel <= 4 ? 4 : 8;
        if (usable(mapped) && mapped >= lo && mapped <= hi) {
            return mapped;
        }
        for (int s = lo; s <= hi; ++s) {
            if (usable(s)) {
                return s;
            }
        }
        return -1;
    }

    // A refused part model is re-probed on its own schedule instead of through
    // a full reconcile: the probe only asks the model DB whether a path loads
    // now, while a reconcile scans the inventory, hashes every weapon and walks
    // the actor tree. The probe sets g_dirty only when a part can really be
    // attached, so the retry no longer costs a reconcile every 1.5 s.
    static void ProbeFailedParts()
    {
        int  nextDelayMs = 0;
        bool ready       = false;
        {
            std::lock_guard lock(g_tablesMutex);
            if (!g_ready) {
                return;
            }
            if (MenuCaptured() || WeaponBuildWindowActive()) {
                // The engine owns the model DB here; ask again after it is done.
                nextDelayMs = 500;
            } else {
                for (int slot = 0; slot < MAX_SLOTS; ++slot) {
                    auto& st = g_state[slot];
                    if (st.partFailures <= 0 || st.partRetries >= kPartRetryLimit ||
                        st.partFailPaths.empty()) {
                        continue;
                    }
                    if (SFEngine::PartModelsAvailable(st.partFailPaths)) {
                        ready = true;
                        continue;
                    }
                    ++st.partRetries;
                    if (st.partRetries < kPartRetryLimit) {
                        const int delay = PartRetryDelay(st.partRetries);
                        if (!nextDelayMs || delay < nextDelayMs) {
                            nextDelayMs = delay;
                        }
                    }
                }
            }
        }
        if (ready) {
            g_dirty.store(true);
            return;
        }
        if (nextDelayMs) {
            Schedule(ProbeFailedParts, nextDelayMs);
        }
    }

    static void ReconcileImpl()
    {
        std::lock_guard lock(g_tablesMutex);
        if (!g_ready) {
            return;
        }
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* root = SFEngine::Player3D();
        if (!player || !root) {
            RequestReconcile(500);
            return;
        }

        static RE::NiAVObject* lastRoot = nullptr;
        if (root != lastRoot) {
            // Tear the displays out of the tree they were attached to before
            // dropping the state; releasing the reference alone would leave
            // the clones (and their shared part templates) parented.
            auto* oldRoot = lastRoot;
            for (int i = 0; i < MAX_SLOTS; ++i) {
                RetireSlot(oldRoot, i);
            }
            lastRoot = root;
            logger::info("display root acquired ({:p})", static_cast<const void*>(root));
            if (Slots::g_verboseLog) {
                SFEngine::LogSceneProbe(root);
            }
        }

        std::vector<SFEngine::InventoryEntry> items;
        SFEngine::ReadInventory(player, items);
        const Npc::WearCtx prevWear = PlayerWearCtx();
        ComputeWearCtx(items);
        const bool wearChanged = !(prevWear == PlayerWearCtx());

        Want want[MAX_SLOTS];
        const int pmode = Slots::g_playerDisplayMode;

        const auto ownsCustom = [&](std::uint32_t formID) {
            for (const auto& c : Slots::g_custom) {
                if (Slots::SpecToForm(c.itemSpec) == formID) {
                    return true;
                }
            }
            return false;
        };

        bool wheelUsed[Slots::FAV_SLOTS]{};

        // Favourite mapping only changes when the game re-reads equipment; the
        // per-favourite lines were flooding the log on every reconcile without
        // telling anything new.
        const bool logFavourites = g_rehash.load();

        for (const auto& item : items) {
            const auto id = item.object->GetFormID();
            if (Slots::IsDisplayBlacklisted(id)) {
                continue;
            }
            auto*      weap = item.object->As<RE::TESObjectWEAP>();
            const bool weapon = weap != nullptr;

            const bool favAllowed = (pmode == 0 || (pmode == 1 && item.equipped)) && g_showFavorites.load();
            if (favAllowed && item.favorite >= 0 && !wheelUsed[item.favorite] &&
                (Slots::g_displayAnyItemType || weapon) &&
                !(item.equipped && !weapon) &&
                !ownsCustom(id)) {
                const int slot = ChooseFavSlot(want, item.favorite, weapon);
                if (slot < 0) {
                    if (logFavourites) {
                        VF_VLOG("fav {:08X} wheel {} rejected (no free slot)", id, item.favorite);
                    }
                } else {
                    wheelUsed[item.favorite] = true;
                    // The game does not render an equipped weapon anywhere
                    // while it is holstered (the actor's 'Weapon' node holds
                    // only the hand IK helpers), so the equipped weapon is
                    // displayed like any other favorite. It is hidden while
                    // the weapon is actually out.
                    want[slot] = { item.object, item.equipped, weapon, item.instanceData, item.extra };
                    if (logFavourites && weapon && Slots::g_verboseLog) {
                        std::string detail;
                        CarryOf(weap, &detail);
                        VF_VLOG("fav {:08X} '{}' carry {} -> slot {} (wheel {}, equipped {})", id,
                            SFEngine::DisplayName(item.object), detail, slot, item.favorite, item.equipped);
                    } else if (logFavourites) {
                        VF_VLOG("fav {:08X} '{}' wheel {} -> slot {}", id, SFEngine::DisplayName(item.object), item.favorite, slot);
                    }
                }
            }

            if (pmode == 2) {
                continue;
            }
            for (int i = 0; i < Slots::CustomCount(); ++i) {
                if (Slots::SpecToForm(Slots::g_custom[i].itemSpec) != id) {
                    continue;
                }
                auto& w = want[Slots::FAV_SLOTS + i];
                if (!w.object) {
                    w = { item.object, item.equipped, weapon, item.instanceData, item.extra };
                }
            }
        }

        if (pmode != 2) {
            for (int i = 0; i < Slots::CustomCount(); ++i) {
                auto& w = want[Slots::FAV_SLOTS + i];
                if (w.object || Slots::g_custom[i].hideNotInInventory) {
                    continue;
                }
                const auto id = Slots::SpecToForm(Slots::g_custom[i].itemSpec);
                if (id) {
                    if (auto* form = RE::TESForm::LookupByID(id)) {
                        w = { form->As<RE::TESBoundObject>(), false, form->As<RE::TESObjectWEAP>() != nullptr, nullptr, nullptr };
                    }
                }
            }
        }

        // A wheel full of favourites that map to no slot is almost always a
        // setting, not a build problem; say so once instead of leaving an
        // empty body with no clue in the log.
        {
            const int favourites =
                std::count_if(items.begin(), items.end(), [](const auto& i) { return i.favorite >= 0; });
            int mapped = 0;
            for (int s = 0; s < MAX_SLOTS; ++s) {
                if (want[s].object) {
                    ++mapped;
                }
            }
            static int loggedState = -1;
            const int  state = !g_showFavorites.load() ? 1 : (pmode == 2 ? 2 : 0);
            if (favourites > 0 && mapped == 0 && state != 0 && state != loggedState) {
                loggedState = state;
                logger::warn("{} favourite(s) mapped to no slot: {}",
                    favourites,
                    state == 1 ? "'show favourites' is off"
                               : "display mode is 'custom slots only'");
            } else if (mapped > 0) {
                loggedState = -1;
            }
        }

        // While the engine needs the shared weapon templates (first-person
        // build window, an equip preview, the moment after a menu closes) no
        // display may be built or rebuilt: it would parent the templates again
        // and leave the held weapon without a model. Existing displays are
        // stowed caches, so this only defers construction, never reloads.
        // The drawn state is read from the live tree: the tick flag can lag a
        // draw by a whole frame budget and a camera swap reconciles right after
        // the engine rebuilt the hand weapon.
        const bool drawnNow = SFEngine::HeldWeaponModelPresent(true) || g_playerWeaponDrawn;
        // AnyStowedWeapon() used to block every build while a single cache was
        // stowed; one stuck cache then froze the whole body (all slots "no
        // display" forever). A build that touches a busy template fails on
        // its own and defers, so the global block is not needed.
        const bool deferWeaponBuild = (IsFirstPerson() && !g_modFirstPerson.load()) ||
                                      WeaponBuildWindowActive() || DrawSettling();

        std::uint32_t equippedForm = 0;
        for (int s = 0; s < MAX_SLOTS; ++s) {
            if (want[s].object && want[s].equipped) {
                equippedForm = want[s].object->GetFormID();
                break;
            }
        }
        g_equippedForm.store(equippedForm);
        if (wearChanged) {
            for (int i = 0; i < MAX_SLOTS; ++i) {
                if (auto* node = g_state[i].node.get()) {
                    ApplySlotTransforms(node, i, g_state[i].formID, GroupAnchor(i), *ActiveTransform(i));
                }
            }
        }

        // One hash pass per transition: every attach stores a fresh hash, so a
        // cached display can only be out of date after an equip or a menu that
        // can swap OMODs.
        const bool rehash = g_rehash.exchange(false);
        if (rehash) {
            // An equip, a wheel pick or a menu can leave the model DB holding
            // models it did not have before; re-arm the probes so a display
            // that was still incomplete gets rebuilt right away.
            for (int i = 0; i < MAX_SLOTS; ++i) {
                if (g_state[i].partFailures > 0) {
                    g_state[i].partRetries = 0;
                }
            }
        }
        for (int slot = 0; slot < MAX_SLOTS; ++slot) {
            auto& w = want[slot];
            if (!w.object) {
                if (g_state[slot].node || g_state[slot].formID) {
                    RetireSlot(root, slot);
                }
                continue;
            }
            if (slot >= Slots::FAV_SLOTS) {
                const auto& def = Slots::g_custom[slot - Slots::FAV_SLOTS];
                if (def.hideWhenEquipped && w.equipped && !w.weapon) {
                    RetireSlot(root, slot);
                    continue;
                }
            }
            // The equipped weapon is shown through the engine's own holstered
            // model while it is adopted; no clone belongs on that slot.
            if (w.equipped && g_adopted.mount && g_adopted.slot == slot &&
                g_adopted.form == w.object->GetFormID()) {
                if (g_state[slot].node) {
                    RetireSlot(root, slot);
                }
                g_state[slot].equipped = true;
                continue;
            }
            // The actor's 3D tree can be rebuilt underneath us (camera swap,
            // load-door transition). A held node that is no longer reachable
            // by name belongs to the old tree and must be replaced. A stowed
            // node is deliberately out of the tree and stays valid.
            bool nodeStale = false;
            if (g_state[slot].node && !g_state[slot].stowed) {
                const std::string name = SlotNodeName(slot);
                nodeStale = SFEngine::FindNode(root, name) != g_state[slot].node.get();
            }
            // A weapon's visible model is its base stub plus the OMOD parts of
            // this instance. Swapping a mod in place keeps the formID, so only
            // the part hash reveals that the cached clone is out of date.
            bool partStale = false;
            if (rehash && w.weapon && g_state[slot].formID == w.object->GetFormID()) {
                const auto hash = SFEngine::WeaponPartHash(w.object, w.extra);
                partStale = g_state[slot].partHash != hash;
            }
            // Socket placements learned from the drawn weapon change where the
            // rebuilt parts belong; the display must pick them up.
            bool placementStale = false;
            if (w.weapon && g_state[slot].formID == w.object->GetFormID()) {
                placementStale = g_state[slot].placementRev !=
                                 SFEngine::PlacementRevision(w.object->GetFormID());
            }
            const bool mismatch = !g_state[slot].formID ||
                                  g_state[slot].objectFormID != w.object->GetFormID() || nodeStale ||
                                  partStale || placementStale;
            // The model DB refuses part models while they are mounted on
            // another actor or still streaming in. That window can last well
            // past a few seconds on a fresh load, so the retries are spread
            // out and refreshed by every menu/equip transition.
            bool retryParts =
                g_state[slot].partFailures > 0 && g_state[slot].partRetries < kPartRetryLimit;
            const int retriesSoFar = g_state[slot].partRetries;
            if (retryParts && !mismatch) {
                // A retry rebuilds the display and loads every part NIF again,
                // which stalls the game thread. Only do that when a refused
                // part can actually be loaded now; a mounted (in-hand) model
                // never becomes free by waiting.
                if (!SFEngine::PartModelsAvailable(g_state[slot].partFailPaths)) {
                    retryParts = false;
                    // The probe schedule below keeps the retry count and only
                    // wakes a reconcile once a refused part actually loads.
                    if (g_state[slot].partRetries < kPartRetryLimit) {
                        Schedule(ProbeFailedParts, PartRetryDelay(g_state[slot].partRetries + 1));
                    }
                    g_state[slot].equipped = w.equipped;
                    UpdateVisibility(slot);
                    continue;
                }
            }
            if (w.weapon && deferWeaponBuild && (mismatch || retryParts)) {
                // A stowed cache that still matches its slot is kept for the
                // restore that follows the build window. Only a real change
                // (delta node, different weapon or mods) retires it: a socket
                // recalibration alone must not throw the clone away, or the
                // slot needs slow model loads again after every draw.
                const bool realMismatch =
                    nodeStale || partStale || g_state[slot].formID != w.object->GetFormID() ||
                    g_state[slot].objectFormID != w.object->GetFormID();
                if (g_state[slot].formID && realMismatch) {
                    RetireSlot(root, slot);
                }
                g_state[slot].equipped = w.equipped;
                UpdateVisibility(slot);
                continue;
            }
            // Sheathing rebuilds the actor tree, and the old clones only lost
            // their bone. Keep them as stowed caches and let the restore path
            // re-attach them into the new tree: no model reloads, so pistols
            // and blades come back instantly instead of waiting for OMOD
            // files the engine is holding.
            if (nodeStale && g_state[slot].node && !g_state[slot].stowed && !partStale &&
                g_state[slot].formID == w.object->GetFormID()) {
                if (StowSlot(slot)) {
                    g_state[slot].equipped = w.equipped;
                    Schedule(RestoreWeaponSlots, 250);
                }
                UpdateVisibility(slot);
                continue;
            }
            // A stowed cache of the same weapon only needs a fresh pose, not a
            // reload: let the restore path put it back (it applies the slot
            // transform) instead of dropping it and paying for model loads
            // after every draw.
            const bool stowedKeep = g_state[slot].stowed && g_state[slot].node && !nodeStale &&
                                    !partStale && g_state[slot].formID == w.object->GetFormID();
            if ((mismatch || retryParts) && !stowedKeep) {
                // A rebuild would need the weapon's part models; while they
                // are unavailable (usually the equipped weapon's own copy
                // holds them) the old display is kept instead of leaving the
                // slot empty until the next weapon switch. Only for the SAME
                // weapon: a slot that now holds a different favourite must not
                // keep the previous weapon's graph at the wrong pose.
                if (w.weapon && g_state[slot].node &&
                    g_state[slot].formID == w.object->GetFormID()) {
                    const auto stalePaths = SFEngine::WeaponPartPaths(w.object, w.extra);
                    if (!stalePaths.empty() && !SFEngine::PartModelsAvailable(stalePaths)) {
                        g_state[slot].equipped = w.equipped;
                        UpdateVisibility(slot);
                        RequestReconcile(1500);
                        continue;
                    }
                }
                RetireSlot(root, slot);
                // While a weapon is out, its hand model owns the shared OMOD
                // templates: any build now would only produce a stub. The
                // holster transition reconciles the displays again, but a draw
                // the flags never noticed gets no transition, so the slot asks
                // on its own once the draw window has closed.
                if (w.weapon && (deferWeaponBuild || drawnNow)) {
                    RequestReconcile(1800);
                    continue;
                }
                // Each slot assembles on its own task (see QueueSlotBuild):
                // a slow or refused build no longer holds the next slots back.
                g_state[slot].partRetries = retryParts ? retriesSoFar + 1
                                                       : (g_state[slot].partFailures > 0 ? 1 : 0);
                QueueSlotBuild(slot, w);
            }
            g_state[slot].equipped = w.equipped;
            UpdateVisibility(slot);
        }

        // A display stowed for one weapon's build stays out of the tree until
        // something asks for it back. Switching the equipped weapon leaves the
        // previous slot stowed with a now-false 'equipped' flag, and the new
        // one may be holstered already, so ask for a restore for any cache
        // that is still out; RestoreWeaponSlots decides which may come back.
        for (int i = 0; i < MAX_SLOTS; ++i) {
            if (g_state[i].stowed) {
                Schedule(RestoreWeaponSlots, 400);
                break;
            }
        }

        VF_VLOG("reconcile: {} inventory item(s), {} favorite(s), {} display(s)", items.size(),
            std::count_if(items.begin(), items.end(), [](const auto& i) { return i.favorite >= 0; }), [&] {
            int n = 0;
            for (int i = 0; i < MAX_SLOTS; ++i) n += g_state[i].node ? 1 : 0;
            return n;
        }());
    }

    void Reconcile()
    {
        __try {
            ReconcileImpl();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            logger::critical("reconcile raised 0x{:08X}; displays skipped", GetExceptionCode());
        }
    }

    //============= Menus & Input =============
    static constexpr const char* kInputCapturingMenus[] = {
        "Console", "PauseMenu", "MainMenu", "LoadingMenu", "InventoryMenu",
        "ExamineMenu", "ExamineConfirmMenu", "ContainerMenu", "BarterMenu",
        "MessageBoxMenu", "LockpickingMenu", "FavoritesMenu", "SleepWaitMenu",
        "LevelUpMenu", "StarMapMenu", "StarmapMenu", "MissionMenu", "DataMenu",
        "ShipBuilderMenu", "ShipInventoryMenu", "ShipHudMenu", "ShipVendorMenu",
        "ShipPurchaseMenu", "CraftingMenu", "TerminalMenu", "BookMenu", "ScannerMenu"
    };

    bool MenuCaptured()
    {
        return !g_openMenus.empty();
    }

    void NoteMenu(const char* name, bool open)
    {
        if (!name) {
            return;
        }
        bool tracked = false;
        for (const char* menu : kInputCapturingMenus) {
            if (_stricmp(name, menu) == 0) {
                tracked = true;
                break;
            }
        }
        if (!tracked) {
            return;
        }
        if (open) {
            g_openMenus.emplace_back(name);
        } else {
            std::erase(g_openMenus, name);
        }
    }

    // Menus that can equip an item close only after the selection is applied,
    // so the game builds the equipped weapon while the menu is still open. The
    // cached displays are dismantled on open (no destruction, no reloads) so
    // that build and the preview builds find the shared templates free.
    void OnMenuOpened(const char* a_name)
    {
        bool equipMenu = false;
        for (const char* menu : kWeaponBuildMenus) {
            if (_stricmp(a_name, menu) == 0) {
                equipMenu = true;
                break;
            }
        }
        if (!equipMenu) {
            return;
        }
        VF_VLOG("menu '{}' opened; stowing weapon displays", a_name);
        StowWeaponSlots();
        RefreshPartRetries();
    }

    void OnMenuClosed(const char* a_name)
    {
        if (_stricmp(a_name, "FavoritesMenu") == 0) {
            // The wheel equips on close, so its build window starts now. The
            // reconcile first refreshes which slot is equipped; the restore
            // then brings back every display the engine no longer needs.
            g_rehash.store(true);
            BeginWeaponBuildWindow(kBuildWindowWheelMs, "favorites selection");
            RequestReconcile(300);
            Schedule(RestoreWeaponSlots, 700);
            VF_VLOG("favorites menu closed; restoring weapon displays in 700 ms");
            return;
        }
        for (const char* menu : kWeaponBuildMenus) {
            if (_stricmp(a_name, menu) == 0) {
                // The engine applies the selection just after the menu closes.
                // Reassemble the cached displays once that build has settled.
                g_rehash.store(true);
                BeginWeaponBuildWindow(kBuildWindowMenuMs, "menu selection");
                Schedule(RestoreWeaponSlots, 600);
                RequestReconcile(700);
                VF_VLOG("menu '{}' closed; restoring weapon displays in 600 ms", a_name);
                return;
            }
        }
    }

    void OnAnimWeaponDrawn()
    {
        g_animStateKnown.store(true);
        g_animDrawn.store(true);
        Schedule([] {
            g_playerWeaponDrawn = true;
            StowContendingSlots();
            MarkDrawIntent();
            ShortenWeaponBuildWindow(1000, "weaponDraw event");
            UpdateVisibilityAll();
            Schedule(RestoreWeaponSlots, 1100);
        }, 0);
    }

    void OnAnimWeaponSheathed()
    {
        g_animStateKnown.store(true);
        g_animDrawn.store(false);
        Schedule([] {
            g_playerWeaponDrawn = false;
            ShortenWeaponBuildWindow(900, "weaponSheathe event");
            UpdateVisibilityAll();
            Schedule(RestoreWeaponSlots, 600);
            RequestReconcile(300);
        }, 0);
    }

    void OnEquipEvent(std::uint32_t a_formID, bool a_equipped)
    {
        // The engine reports one equip twice in a row; the second report would
        // only repeat the stow and the window.
        static std::uint32_t lastForm     = 0;
        static bool          lastEquipped = false;
        static long long     lastAt       = 0;
        const long long      now          = NowMs();
        if (a_formID == lastForm && a_equipped == lastEquipped && now - lastAt < 400) {
            return;
        }
        lastForm     = a_formID;
        lastEquipped = a_equipped;
        lastAt       = now;
        auto* form = RE::TESForm::LookupByID(a_formID);
        if (!form || !form->As<RE::TESObjectWEAP>()) {
            g_dirty.store(true);
            return;
        }
        // Equipping a weapon rebuilds the held model from the shared OMOD
        // templates. Only the displays contending with that build leave the
        // tree, so the rest of the body keeps showing; nothing is reloaded and
        // the stowed caches return once the build settles.
        if (a_equipped) {
            g_equippedForm.store(a_formID);
            MarkDrawIntent();
        } else if (g_equippedForm.load() == a_formID) {
            g_equippedForm.store(0);
        }
        StowContendingSlots();
        g_rehash.store(true);
        BeginWeaponBuildWindow(kBuildWindowDrawMs, "equip");
        RefreshPartRetries();
        Schedule(RestoreWeaponSlots, 1200);
        g_dirty.store(true);
    }

    static bool BindDown(int hk)
    {
        if (hk == 0) {
            return false;
        }
        if (hk & 0x10000) {
            return (EngineInput::g_padMask & (hk & 0xFFFF)) != 0;
        }
        if (!EngineInput::g_keyDown[hk & 0xFF]) {
            return false;
        }
        return (Slots::CurrentMods() & ~Slots::ModClassOfVk(hk & 0xFF)) == (hk & 0xE0000);
    }

    bool IsWeaponDrawn()
    {
        // No animation graph variable exposes this state in Starfield; the
        // engine's own held model under the actor's 'Weapon' node does.
        return SFEngine::HeldWeaponModelPresent();
    }

    static void ToggleCustomEquip(int index)
    {
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* manager = RE::ActorEquipManager::GetSingleton();
        const auto& def = Slots::g_custom[index];
        const auto id = Slots::SpecToForm(def.itemSpec);
        auto* form = id ? RE::TESForm::LookupByID(id) : nullptr;
        if (!player || !manager || !form) {
            return;
        }
        if (!EquippedForm(id)) {
            // The held model is built during EquipObject; the shared OMOD
            // templates must be free by then, and the weapon being equipped
            // can share a receiver with any other favourite's display. The
            // cached clones come back once the engine has finished the build.
            StowWeaponSlots();
            BeginWeaponBuildWindow(kBuildWindowDrawMs, "custom equip");
            Schedule(RestoreWeaponSlots, 1200);
        }
        RE::BGSObjectInstance instance(form, nullptr);
        if (EquippedForm(id)) {
            manager->UnequipObject(player, instance, nullptr, true, true, true, true, nullptr);
        } else {
            manager->EquipObject(player, instance, nullptr, true, true, true, true, false);
        }
        RequestReconcile(150);
    }

    static void ToggleGroupEquip(int index)
    {
        const auto& group = Slots::g_groups[index];
        bool anyEquipped = false;
        for (int i = 0; i < Slots::CustomCount(); ++i) {
            if (Slots::g_custom[i].group == group.id && EquippedForm(Slots::SpecToForm(Slots::g_custom[i].itemSpec))) {
                anyEquipped = true;
                break;
            }
        }
        for (int i = 0; i < Slots::CustomCount(); ++i) {
            if (Slots::g_custom[i].group != group.id) {
                continue;
            }
            const auto id = Slots::SpecToForm(Slots::g_custom[i].itemSpec);
            if (!id) {
                continue;
            }
            if (anyEquipped != EquippedForm(id)) {
                ToggleCustomEquip(i);
            }
        }
    }

    static bool EquippedForm(std::uint32_t formID)
    {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) {
            return false;
        }
        auto guard = player->inventoryList.LockRead();
        auto* inv = *guard;
        if (!inv) {
            return false;
        }
        for (const auto& item : inv->data) {
            if (item.object && item.object->GetFormID() == formID && item.IsEquipped()) {
                return true;
            }
        }
        return false;
    }

    static bool CodeMatches(int code, int hk)
    {
        if (hk == 0) {
            return false;
        }
        if (code & 0x10000) {
            return code == hk;
        }
        return code == (hk & 0xFF) &&
               (Slots::CurrentMods() & ~Slots::ModClassOfVk(code)) == (hk & 0xE0000);
    }

    static void ToggleOverlay()
    {
        if (!Slots::g_enableOverlay) {
            return;
        }
        if (!Overlay::g_open.load()) {
            // The Present hook is installed only now: during loading and normal
            // play the plugin must not touch DXGI/D3D12 at all.
            if (!Overlay::Install()) {
                Hud("Holstered Gear: overlay unavailable");
                return;
            }
        }
        Overlay::g_open = !Overlay::g_open.load();
        Hud(Overlay::g_open.load() ? "Holstered Gear: editor opened" : "Holstered Gear: editor closed");
    }

    static void ProcessInput()
    {
        if (MenuCaptured()) {
            EngineInput::ConsumePressed();
            return;
        }
        if (Overlay::g_open.load()) {
            if (Overlay::g_hotkeyCapture.load()) {
                return;
            }
            for (int code : EngineInput::ConsumePressed()) {
                if (CodeMatches(code, Slots::g_openKey)) {
                    ToggleOverlay();
                }
            }
            return;
        }

        for (int code : EngineInput::ConsumePressed()) {
            if (CodeMatches(code, Slots::g_hideAllKey)) {
                g_hideAll = !g_hideAll;
                UpdateVisibilityAll();
                Hud(g_hideAll ? "Holstered Gear: displays hidden" : "Holstered Gear: displays shown");
                continue;
            }
            if (CodeMatches(code, Slots::g_openKey)) {
                ToggleOverlay();
                continue;
            }
            for (int i = 0; i < Slots::CustomCount(); ++i) {
                if (CodeMatches(code, Slots::g_custom[i].hotkey)) {
                    ToggleCustomEquip(i);
                }
            }
            for (int i = 0; i < Slots::GroupCount(); ++i) {
                if (CodeMatches(code, Slots::g_groups[i].hotkey)) {
                    ToggleGroupEquip(i);
                }
            }
        }
    }

    // The actor's 3D tree is not stable across camera swaps and load
    // transitions. Detect a rebuilt skeleton or a node the engine dropped and
    // let Reconcile replace the stale clones.
    static void ValidateTree()
    {
        std::lock_guard lock(g_tablesMutex);
        auto* root = SFEngine::Player3D();
        static RE::NiAVObject* knownRoot  = nullptr;
        static RE::NiAVObject* knownHips  = nullptr;
        static long long       lastCheck  = 0;
        const long long        now        = NowMs();
        // The hips lookup walks the whole skeleton; once a second is enough to
        // notice a rebuilt tree, and a changed root is checked every tick.
        auto* hips = knownHips;
        if (root && (root != knownRoot || now - lastCheck >= 1000)) {
            hips      = SFEngine::FindNode(root, "C_hips");
            lastCheck = now;
        }
        if (root && (root != knownRoot || hips != knownHips)) {
            knownRoot = root;
            knownHips = hips;
            if (!g_dirty.exchange(true)) {
                VF_VLOG("display tree changed ({:p}, hips {:p}); rebuilding",
                    static_cast<const void*>(root), static_cast<const void*>(hips));
            }
        }
        if (IsFirstPerson()) {
            return;
        }
        for (int i = 0; i < MAX_SLOTS; ++i) {
            auto* node = g_state[i].node.get();
            if (node && !g_state[i].stowed && !node->parent) {
                VF_VLOG("slot {}: node detached from the tree; rebuilding", i);
                g_dirty.store(true);
                break;
            }
        }
    }

    // Runs at 25 ms so the displays are out of the tree before the engine's
    // draw build asks the model DB for the shared OMOD templates. The 150 ms
    // tick would sometimes come too late.
    static void PollDrawKey()
    {
        if (g_ready && !MenuCaptured()) {
            const std::uint32_t drawVk  = SFEngine::DrawWeaponKeyCode() & 0xFF;
            const std::uint32_t padMask = SFEngine::DrawWeaponPadMask();
            static std::uint32_t lastPress     = 0;
            static std::uint32_t lastLmb       = 0;
            static std::uint32_t lastRmb       = 0;
            static bool          prevHeld      = false;
            static bool          prevPad       = false;
            static bool          stowedForHold = false;
            static long long     pressAt       = 0;
            const long long      now           = NowMs();
            if (drawVk) {
                const auto presses = EngineInput::g_keyPresses[drawVk].load(std::memory_order_relaxed);
                if (presses != lastPress) {
                    lastPress = presses;
                    pressAt   = now;
                }
            }
            const bool keyHeld = drawVk && EngineInput::g_keyDown[drawVk];
            // The ready control is shared with reload (WeaponReadyReload): a
            // tap is a reload, only the hold draws or holsters. Stowing on the
            // key-down edge would blink the back displays on every reload.
            if (keyHeld && !stowedForHold && pressAt && now - pressAt >= 250) {
                stowedForHold = true;
                // The hand build needs the shared model-DB entries every
                // modular display grafts, so they all leave the tree for it;
                // RestoreWeaponSlots brings the non-drawn ones back.
                StowContendingSlots();
                MarkDrawIntent();
                BeginWeaponBuildWindow(kBuildWindowPollMs, "draw key held");
            }
            if (prevHeld && !keyHeld) {
                pressAt       = 0;
                stowedForHold = false;
                // Releasing after a hold usually holsters the weapon; the
                // engine rebuilds its holstered copy from the shared OMOD
                // templates right then, so no display may come back until it
                // settles. RestoreWeaponSlots honours the window.
                BeginWeaponBuildWindow(kBuildWindowHolsterMs, "draw key released");
                Schedule(RestoreWeaponSlots, 1300);
            }
            prevHeld = keyHeld;
            // Gamepad ready button: a plain press, no tap/hold split.
            const bool padHeld = padMask && (EngineInput::g_padMask & padMask) != 0;
            if (padHeld && !prevPad) {
                StowContendingSlots();
                MarkDrawIntent();
                BeginWeaponBuildWindow(kBuildWindowPollMs, "pad draw");
            }
            if (prevPad && !padHeld) {
                BeginWeaponBuildWindow(kBuildWindowHolsterMs, "pad released");
                Schedule(RestoreWeaponSlots, 1300);
            }
            prevPad = padHeld;
            // Attack or aim draws a holstered weapon before the hand model
            // exists. Only a press while nothing is out needs the early stow,
            // so shooting never touches the displays.
            const auto lmb = EngineInput::g_keyPresses[VK_LBUTTON].load(std::memory_order_relaxed);
            const auto rmb = EngineInput::g_keyPresses[VK_RBUTTON].load(std::memory_order_relaxed);
            if ((lmb != lastLmb || rmb != lastRmb) && !g_playerWeaponDrawn &&
                !(IsFirstPerson() && !g_modFirstPerson.load())) {
                StowContendingSlots();
                MarkDrawIntent();
                BeginWeaponBuildWindow(kBuildWindowPollMs, "attack draw");
            }
            // Aiming (RMB) with a scoped weapon keeps the game in its aim
            // state; when the button comes up the rest of the body must show
            // again right then, not after the weapon is holstered.
            const bool rmbHeld = EngineInput::g_keyDown[VK_RBUTTON];
            static bool prevRmbHeld = false;
            if (prevRmbHeld && !rmbHeld) {
                Schedule(RestoreWeaponSlots, 150);
                Schedule([] { UpdateVisibilityAll(); }, 250);
            }
            prevRmbHeld   = rmbHeld;
            lastLmb       = lmb;
            lastRmb       = rmb;
            g_drawKeyDown = keyHeld || padHeld;
        }
        // 25 ms matches the input thread so the displays leave the tree on the
        // same frame the engine starts building the held weapon.
        Schedule(PollDrawKey, 25);
    }

    // Periodic slot scan: finds a display that is missing, detached from the
    // live tree, or carries no renderable geometry and schedules that one
    // slot's rebuild. Covers refused OMOD models (streaming after a load) and
    // lost restores without waiting for the player to touch the wheel.
    static void ScanSlots()
    {
        if (MenuCaptured() || g_hideAll || g_drawKeyDown || DrawSettling() ||
            WeaponBuildWindowActive() || g_playerWeaponDrawn ||
            SFEngine::HeldWeaponModelPresent(false)) {
            return;
        }
        auto* root = SFEngine::Player3D();
        if (!root) {
            return;
        }
        static long long lastTouch[Slots::MAX_INDEX]{};
        static int       scanNo = 0;
        const long long  now    = NowMs();
        std::lock_guard  lock(g_tablesMutex);
        int              displays = 0;
        int              missing  = 0;
        int              empty    = 0;
        for (int i = 0; i < MAX_SLOTS; ++i) {
            auto& st = g_state[i];
            const bool wanted = st.formID || g_slotWant[i].object;
            if (!wanted) {
                continue;
            }
            ++displays;
            if (st.stowed) {
                continue;  // the restore path owns stowed caches
            }
            if (g_adopted.mount && g_adopted.slot == i) {
                continue;  // the engine's borrowed model is showing this slot
            }
            const bool attached =
                st.node && SFEngine::FindNode(root, SlotNodeName(i)) == st.node.get();
            const bool shown = attached && SFEngine::DisplayHasGeometry(st.node.get());
            if (attached && shown) {
                continue;
            }
            if (lastTouch[i] != 0 && now - lastTouch[i] < 4000) {
                continue;
            }
            lastTouch[i] = now;
            if (attached) {
                ++empty;
                VF_VLOG("slot scan: slot {} {:08X} has no visible geometry; rebuilding", i, st.formID);
            } else if (st.node) {
                ++missing;
                VF_VLOG("slot scan: slot {} {:08X} is detached from the body; rebuilding", i, st.formID);
            } else {
                ++missing;
                VF_VLOG("slot scan: slot {} {:08X} has no display; rebuilding", i, st.formID);
            }
            if (st.node) {
                RetireSlot(root, i);
            }
            RequestReconcile(300);
        }
        if (missing || empty) {
            VF_VLOG("slot scan #{}: {} display(s), {} empty, {} detached", ++scanNo, displays, empty,
                missing);
        }
    }

    //============= Engine model adoption =============
    // The game renders the equipped weapon holstered by itself (backpack
    // holster on a spacesuit). For that one weapon the clone machinery is
    // unnecessary: borrow the engine's model, park it at the favourite's slot
    // while the weapon is sheathed, and hand it back when a draw starts.
    static bool NameHasCI(const char* a_name, const char* a_needle)
    {
        if (!a_name || !*a_name || !a_needle || !*a_needle) {
            return false;
        }
        const std::size_t len = std::strlen(a_needle);
        for (const char* p = a_name; *p; ++p) {
            if (_strnicmp(p, a_needle, len) == 0) {
                return true;
            }
        }
        return false;
    }

    static bool InLiveTree(RE::NiAVObject* a_node)
    {
        return SFEngine::ObjectInTree(SFEngine::Player3D(), a_node);
    }

    // The engine's holstered weapon hangs as a child of one of the backpack
    // holster nodes; returns the weapon root and the node it hangs under.
    // Every node read goes through the SEH-guarded helpers: this runs on a
    // worker thread while the game may be rebuilding the actor tree.
    static std::pair<RE::NiAVObject*, RE::NiAVObject*> FindEngineHolsteredWeapon(RE::NiAVObject* a_root)
    {
        struct Item
        {
            RE::NiAVObject* obj;
            RE::NiAVObject* parent;
            bool            holster;
        };
        Item stack[2048];
        int  count = 1;
        stack[0]   = { a_root, nullptr, false };
        while (count > 0) {
            const auto item = stack[--count];
            char       nm[96]{};
            if (!item.obj || !SFEngine::GetNodeName(item.obj, nm, sizeof(nm))) {
                continue;
            }
            if (std::strncmp(nm, "HG_Slot", 7) == 0) {
                continue;
            }
            const bool holster = item.holster || NameHasCI(nm, "backpackholster") ||
                                 NameHasCI(nm, "backpack_holster");
            // Pistols are parked on the suit's own weapon mounts instead of the
            // backpack holster, so a weapon root under 'Weapon'/'WeaponLeft'
            // counts as well.
            if (item.parent && (NameHasCI(nm, "receiver") || NameHasCI(nm, "bullpup"))) {
                bool ok = holster;
                if (!ok) {
                    char pn[96]{};
                    if (SFEngine::GetNodeName(item.parent, pn, sizeof(pn))) {
                        ok = _stricmp(pn, "Weapon") == 0 || _stricmp(pn, "WeaponLeft") == 0;
                    }
                }
                if (ok) {
                    return { item.obj, item.parent };
                }
            }
            std::uintptr_t kids[32]{};
            const int      n = SFEngine::CollectChildPtrs(item.obj, kids, 32);
            for (int i = 0; i < n && count < 2048; ++i) {
                if (kids[i]) {
                    stack[count++] = { reinterpret_cast<RE::NiAVObject*>(kids[i]), item.obj, holster };
                }
            }
        }
        return { nullptr, nullptr };
    }

    static void AdoptRelease()
    {
        if (!g_adopted.mount) {
            g_adopted.slot = -1;
            g_adopted.form = 0;
            return;
        }
        if (SFEngine::SkeletonReady() && InLiveTree(g_adopted.mount.get())) {
            SFEngine::SetLocalTransform(g_adopted.mount.get(), g_adopted.mountLocal);
        }
        if (g_adopted.slot >= 0) {
            VF_VLOG("adopted holster mount released (slot {} form {:08X})", g_adopted.slot, g_adopted.form);
        }
        g_adopted.mount.reset();
        g_adopted.weapon.reset();
        g_adopted.mountParent.reset();
        g_adopted.bone.reset();
        g_adopted.slot = -1;
        g_adopted.form = 0;
    }

    static void AdoptTick()
    {
        std::lock_guard lock(g_tablesMutex);
        // Parked: the mount-based placement never matched the clone poses
        // reliably and its adopt/release cycles fed the rebuild churn. The
        // clone path handles the equipped weapon instead.
        AdoptRelease();
        return;
        // Mid-load the actor tree is being rebuilt; touching borrowed nodes
        // then faults on a worker thread. Wait for the full skeleton.
        if (!SFEngine::SkeletonReady()) {
            g_adopted.mount.reset();
            g_adopted.weapon.reset();
            g_adopted.mountParent.reset();
            g_adopted.bone.reset();
            g_adopted.slot = -1;
            g_adopted.form = 0;
            return;
        }
        auto*     root = SFEngine::Player3D();
        const auto form = g_equippedForm.load();
        int        slot = -1;
        if (root && form) {
            for (int i = 0; i < MAX_SLOTS; ++i) {
                const auto& st = g_state[i];
                if (st.weapon && (st.equipped || st.formID == form)) {
                    slot = i;
                    break;
                }
            }
        }
        const long long intentAt = g_drawIntentMs.load();
        const bool      pending =
            g_drawKeyDown || DrawSettling() || WeaponBuildWindowActive() || MenuCaptured() ||
            g_hideAll || (IsFirstPerson() && !g_modFirstPerson.load()) || g_playerWeaponDrawn ||
            (form != 0 && !g_drawModelSeen.load() && intentAt != 0 && NowMs() - intentAt < 7000);
        if (pending || slot < 0 || form == 0) {
            AdoptRelease();
            return;
        }
        if (g_adopted.mount &&
            (!InLiveTree(g_adopted.mount.get()) || g_adopted.slot != slot || g_adopted.form != form)) {
            AdoptRelease();
        }
        if (!g_adopted.mount) {
            const auto holster = FindEngineHolsteredWeapon(root);
            if (!holster.first || !holster.second) {
                return;  // no engine copy to adopt; the clone path covers the slot
            }
            auto* bone        = SFEngine::FindSkeletonNode(root, Slots::g_slots[slot].bone);
            auto* mountParent = reinterpret_cast<RE::NiAVObject*>(holster.second->parent);
            RE::NiTransform originalLocal;
            if (!bone || !mountParent ||
                !SFEngine::GetLocalTransform(holster.second, originalLocal)) {
                return;
            }
            // The engine model replaces the clone. Keep the slot's identity
            // (form/equipped flags): RetireSlot would clear them, the slot
            // lookup would fail next tick and adoption would oscillate.
            {
                auto& st = g_state[slot];
                if (st.node) {
                    ReleaseParts(st.node.get(), st.parts);
                    if (st.node->parent) {
                        SceneGraph::Detach(st.node.get());
                    }
                    st.node.reset();
                    st.stowed = true;
                }
            }
            g_adopted.mount       = RE::NiPointer<RE::NiAVObject>(holster.second);
            g_adopted.mountParent = RE::NiPointer<RE::NiAVObject>(mountParent);
            g_adopted.weapon      = RE::NiPointer<RE::NiAVObject>(holster.first);
            g_adopted.mountLocal  = originalLocal;
            g_adopted.bone        = RE::NiPointer<RE::NiAVObject>(bone);
            g_adopted.slot        = slot;
            g_adopted.form        = form;
            VF_VLOG("adopted engine holster mount for {:08X} at slot {}", form, slot);
        }
        // Place the weapon by moving the mount it hangs under, never the
        // weapon itself: the engine re-attaches its copy to this node on its
        // own updates, so a mount transform is the one thing both sides agree
        // on and the model stops jumping between positions.
        auto* mount  = g_adopted.mount.get();
        auto* bone   = g_adopted.bone.get();
        auto* parent = g_adopted.mountParent.get();
        RE::NiTransform boneW, parentW;
        if (!SFEngine::GetWorldTransform(bone, boneW) ||
            !SFEngine::GetWorldTransform(parent, parentW) ||
            !SFEngine::ObjectInTree(root, bone) || !SFEngine::ObjectInTree(root, mount) ||
            !SFEngine::SkeletonReady()) {
            return;
        }
        const auto* m = ActiveTransformFor(slot, form);
        if (!m) {
            return;
        }
        const auto* g        = GroupAnchor(slot);
        const auto  pack     = g_packForm != 0 && Slots::IsBackSlot(slot);
        const RE::NiMatrix3 catRot =
            CategoryRotation(slot, form, Slots::g_slots[slot].bone);
        const RE::NiPoint3 catOff = CategoryOffset(slot, form, pack);
        RE::NiMatrix3      wantLocalR = catRot * SFEngine::EulerXYZ(m->rx, m->ry, m->rz);
        RE::NiPoint3       wantLocalT{ m->px, m->py, m->pz };
        wantLocalT = wantLocalT + catOff;
        float wantLocalS = m->scale;
        if (g) {
            const RE::NiMatrix3 grot = SFEngine::EulerXYZ(g->rx, g->ry, g->rz);
            const RE::NiPoint3  rel{ m->px * g->scale, m->py * g->scale, m->pz * g->scale };
            wantLocalT = RE::NiPoint3{ g->px, g->py, g->pz } + grot * rel + catOff;
            wantLocalR = grot * wantLocalR;
            wantLocalS *= g->scale;
        }
        const RE::NiMatrix3 wantR = boneW.rotate * wantLocalR;
        const RE::NiPoint3  wantT = boneW.translate + boneW.rotate * (wantLocalT * boneW.scale);
        const float         wantS = wantLocalS * boneW.scale;
        // The engine's weapon root keeps its own local transform on the mount;
        // solve mount = desired weapon world * inverse(weapon local) so the
        // model lands with exactly the pose our clones use.
        RE::NiTransform weaponLocal;
        bool            haveWeapon =
            g_adopted.weapon && SFEngine::ObjectInTree(root, g_adopted.weapon.get()) &&
            SFEngine::GetLocalTransform(g_adopted.weapon.get(), weaponLocal);
        if (!haveWeapon) {
            std::uintptr_t kids[16]{};
            const int      n = SFEngine::CollectChildPtrs(mount, kids, 16);
            for (int i = 0; i < n && !haveWeapon; ++i) {
                auto* kid = reinterpret_cast<RE::NiAVObject*>(kids[i]);
                char  nm[96]{};
                if (!kid || !SFEngine::GetNodeName(kid, nm, sizeof(nm))) {
                    continue;
                }
                if (NameHasCI(nm, "receiver") || NameHasCI(nm, "bullpup")) {
                    if (SFEngine::GetLocalTransform(kid, weaponLocal)) {
                        g_adopted.weapon = RE::NiPointer<RE::NiAVObject>(kid);
                        haveWeapon       = true;
                    }
                }
            }
        }
        if (!haveWeapon) {
            weaponLocal.MakeIdentity();
        }
        const float weaponScale = weaponLocal.scale > 0.0001f ? weaponLocal.scale : 1.0f;
        const float mountScale  = wantS / weaponScale;
        const RE::NiMatrix3 lmInvR = weaponLocal.rotate.Transpose();
        const RE::NiMatrix3 mountR  = wantR * lmInvR;
        const RE::NiPoint3  mountT =
            wantT - (wantR * (lmInvR * weaponLocal.translate)) * (wantS / weaponScale);
        RE::NiTransform mountLocal;
        const float     parentScale = parentW.scale > 0.0001f ? parentW.scale : 1.0f;
        mountLocal.rotate    = parentW.rotate.Transpose() * mountR;
        mountLocal.translate = parentW.rotate.Transpose() * (mountT - parentW.translate) *
                               (1.0f / parentScale);
        mountLocal.scale = mountScale / parentScale;
        SFEngine::SetLocalTransform(mount, mountLocal);
    }

    // A draw can lose its race with our template release (aim draws start
    // instantly): the engine then has no model to put into the hand. Re-issue
    // the equip like the game's own holster refresh does, which rebuilds the
    // weapon 3D against free templates.
    static void ForceRebuildHeldWeapon(std::uint32_t a_formID)
    {
        auto* player  = RE::PlayerCharacter::GetSingleton();
        auto* manager = RE::ActorEquipManager::GetSingleton();
        auto* form    = a_formID ? RE::TESForm::LookupByID(a_formID) : nullptr;
        auto* bound   = form ? form->As<RE::TESBoundObject>() : nullptr;
        if (!player || !manager || !bound) {
            return;
        }
        VF_VLOG("held weapon missing after a draw; re-equip cycle {:08X}", a_formID);
        RE::BGSObjectInstance instance(bound, nullptr);
        manager->UnequipObject(player, instance, nullptr, true, true, true, true, nullptr);
        Schedule(
            [a_formID] {
                auto* p = RE::PlayerCharacter::GetSingleton();
                auto* m = RE::ActorEquipManager::GetSingleton();
                auto* f = RE::TESForm::LookupByID(a_formID);
                auto* b = f ? f->As<RE::TESBoundObject>() : nullptr;
                if (p && m && b) {
                    RE::BGSObjectInstance inst(b, nullptr);
                    m->EquipObject(p, inst, nullptr, true, true, true, true, false);
                }
            },
            150);
    }

    static void Tick()
    {
        if (g_ready) {
            // Menus own the shared weapon templates and equip-preview weapons
            // while open; nothing may be built or scanned until they close.
            if (MenuCaptured()) {
                g_drawKeyDown = false;
                Schedule(Tick, 150);
                return;
            }
            static bool prevFirstPerson = false;
            const bool firstPerson = IsFirstPerson();
            if (firstPerson != prevFirstPerson) {
                prevFirstPerson = firstPerson;
                if (firstPerson && !g_modFirstPerson.load()) {
                    // Nothing of the body renders here; freeing the shared
                    // weapon templates lets the game build the first-person
                    // weapon as soon as it is drawn.
                    StowWeaponSlots();
                } else if (!firstPerson) {
                    Schedule(RestoreWeaponSlots, 100);
                }
                // The camera swap rebuilds the actor's weapon 3D too.
                BeginWeaponBuildWindow(kBuildWindowMenuMs, "camera swap");
                g_dirty.store(true);
                UpdateVisibilityAll();
            }
            // The draw/holster control starts a build of the held weapon from
            // the shared OMOD templates. PollDrawKey releases the displays on
            // the key edge; the engine's own held model is the fallback for
            // draws that do not come from the key (gamepad, script).
            // The first-person arms rig has its own 'Weapon' mount under
            // C_Chest carrying the FP model; counting it as "drawn" left every
            // display hidden after the camera returned to third person.
            const bool fpBodyHidden = firstPerson && !g_modFirstPerson.load();
            // Once the animation graph has reported a state, trust it: the
            // geometry heuristic kept flipping on parked weapon copies and
            // made the same slot hide and show (or duplicate the held gun).
            const bool animKnown = g_animStateKnown.load();
            const bool drawn     = fpBodyHidden ? false : (animKnown ? g_animDrawn.load() : IsWeaponDrawn());
            if (drawn != g_playerWeaponDrawn) {
                // Drawing or holstering rebuilds the held weapon's 3D.
                g_playerWeaponDrawn = drawn;
                if (drawn) {
                    g_drawModelSeen.store(true);
                    // A modular display that was still in the tree when the
                    // hand model appeared held the shared OMOD templates the
                    // build needed, so the hand is likely just the stub.
                    const auto equipped = g_equippedForm.load();
                    for (int i = 0; i < MAX_SLOTS; ++i) {
                        const auto& st = g_state[i];
                        if (st.weapon && st.node && !st.stowed && !st.assembled && st.formID == equipped) {
                            logger::warn("held weapon {:08X} built while its display (slot {}) was attached; "
                                         "the hand model may be incomplete", equipped, i);
                            break;
                        }
                    }
                    // Draws that do not come from the polled key (gamepad,
                    // scripts) are noticed only now, while the engine may still
                    // be grafting parts, so free the drawn weapon's templates.
                    StowContendingSlots();
                    MarkDrawIntent();
                    // The hand model exists, so the build that needed the
                    // shared templates is over; only the part attach remains.
                    ShortenWeaponBuildWindow(1000, "held model present");
                    // Displays stowed for this draw (attack/aim edge included)
                    // come back as soon as the hand model has settled; the
                    // drawn weapon's own display stays out until holstered.
                    Schedule(RestoreWeaponSlots, 900);
                    // Let the engine finish mounting the OMOD parts, then learn
                    // where each one sits (and dump the hierarchy when verbose)
                    // so holstered displays can assemble the same way.
                    {
                        const auto formID = g_equippedForm.load();
                        Schedule([formID] { SFEngine::ProbeHeldWeaponTree(formID); }, 1500);
                        // Slow draws keep grafting parts well past the first
                        // probe; a second pass learns the sockets that appeared
                        // late and bumps the revision so the displays rebuild.
                        Schedule([formID] { SFEngine::ProbeHeldWeaponTree(formID); }, 4000);
                    }
                } else {
                    // The weapon went back to the holster: the engine builds
                    // the holstered model next, so the window stays up until
                    // that build has settled, then the displays return.
                    ShortenWeaponBuildWindow(1200, "holstered");
                    Schedule(RestoreWeaponSlots, 1300);
                    RequestReconcile(600);
                }
                UpdateVisibilityAll();
            }
            // A cache left stowed outside any draw/build must not stay out:
            // the engine may have dropped the restore scheduled at holster
            // time. Ask again until it is back (the restore itself checks the
            // build window and the drawn weapon).
            {
                static long long lastStrayRestore = 0;
                bool             strayStowed      = false;
                {
                    std::lock_guard lock(g_tablesMutex);
                    for (int i = 0; i < MAX_SLOTS && !strayStowed; ++i) {
                        strayStowed = g_state[i].stowed;
                    }
                }
                const long long intentAt  = g_drawIntentMs.load();
                const bool      buildSettled =
                    !intentAt || NowMs() - intentAt > 4000;  // a slow draw may still be assembling
                if (strayStowed && !g_playerWeaponDrawn && !g_drawKeyDown && !DrawSettling() &&
                    !WeaponBuildWindowActive() && buildSettled &&
                    NowMs() - lastStrayRestore >= 2000) {
                    lastStrayRestore = NowMs();
                    Schedule(RestoreWeaponSlots, 300);
                }
            }
            // Keep the body complete on its own: a slot whose display is
            // missing or empty (refused models, lost restore) is rebuilt on a
            // slow per-slot timer.
            {
                static long long lastScan = 0;
                if (NowMs() - lastScan >= 2500) {
                    lastScan = NowMs();
                    ScanSlots();
                }
            }
            // Keep the equipped weapon parked on its slot using the engine's
            // own holstered model, or hand it back while a draw is in flight.
            AdoptTick();
            // Diagnostic stage: learn the animation event names the game uses
            // for drawing and sheathing, for a reliable drawn-state source.
            {
                static long long lastTry = 0;
                if (NowMs() - lastTry >= 2000) {
                    lastTry = NowMs();
                    SFEngine::AttachAnimSink();
                }
            }
            // A draw that never produced its hand model lost the race with
            // our template release: re-issue the equip once per attempt.
            {
                static long long firedForIntent = 0;
                const long long  intentAt       = g_drawIntentMs.load();
                const auto       equipped       = g_equippedForm.load();
                const long long  age            = intentAt ? NowMs() - intentAt : -1;
                if (equipped && !g_playerWeaponDrawn && !g_drawModelSeen.load() &&
                    !SFEngine::HeldWeaponModelPresent(false) && intentAt != 0 &&
                    intentAt != firedForIntent && age > 1500 && age < 4500 && !MenuCaptured() &&
                    !g_drawKeyDown) {
                    firedForIntent = intentAt;
                    ForceRebuildHeldWeapon(equipped);
                }
            }
            // Socket placements can only be learned from an assembled engine
            // copy; a sheathed spacesuit weapon keeps one in the backpack
            // holster, so a favourite that was never drawn still assembles its
            // display completely after being equipped once.
            if (!g_playerWeaponDrawn) {
                static std::uint32_t captureForm  = 0;
                static int           captureTries = 0;
                static long long     captureAt    = 0;
                const auto           equipped     = g_equippedForm.load();
                if (equipped != captureForm) {
                    captureForm  = equipped;
                    captureTries = 0;
                }
                if (equipped && captureTries < 6 && NowMs() - captureAt >= 2000) {
                    captureAt = NowMs();
                    ++captureTries;
                    Schedule([equipped] { SFEngine::CaptureHeldPlacements(equipped); }, 0);
                }
            }
            ProcessInput();
            ValidateTree();
            if (g_dirty.exchange(false)) {
                Reconcile();
            }
            if (Slots::g_enableOverlay) {
                static bool prevOpen = false;
                if (const bool open = Overlay::g_open.load(); open != prevOpen) {
                    prevOpen = open;
                    UpdateVisibilityAll();
                }
            }
        }
        Schedule(Tick, 150);
    }

    void InstallHotkeyPolling()
    {
        EngineInput::Install();
        SFEngine::SetWeaponAnimCallbacks(&OnAnimWeaponDrawn, &OnAnimWeaponSheathed);
        g_ready = true;
        Schedule(Tick, 500);
        Schedule(PollDrawKey, 1000);
    }

    void SetHideAll(bool a_hide)
    {
        // Callers include the overlay's Present hook (render thread) and other
        // mods' threads; node flags may only change on the game thread.
        Schedule([a_hide] {
            g_hideAll = a_hide;
            UpdateVisibilityAll();
        }, 0);
    }

    void SetShowFavorites(bool a_show)
    {
        if (g_showFavorites.exchange(a_show) == a_show) {
            return;
        }
        // Called from the OSF Settings callback thread; visibility is applied
        // on the game thread. Say it out loud: with the switch off the whole
        // body empties and it reads like a broken graph, which is not.
        logger::info("favourites display switched {}", a_show ? "on" : "off");
        Hud(a_show ? "Holstered Gear: favourites shown" : "Holstered Gear: favourites hidden");
        RequestReconcile(0);
    }

    void SetModThirdPerson(bool a_on)
    {
        Schedule([a_on] {
            g_modThirdPerson.store(a_on);
            UpdateVisibilityAll();
        }, 0);
    }

    void OnPreLoadGame()
    {
        RetireAll();
        Npc::Reset();
    }

    void OnPostLoadGame()
    {
        g_dirty.store(true);
        g_rehash.store(true);
        Npc::MarkDirty();
        RequestReconcile(500);
        RequestReconcile(1500);
        RequestReconcile(3500);
    }

    //============= Names / HUD =============
    const char* PadButtonName(std::uint32_t mask)
    {
        switch (mask) {
        case 0x0001: return "Pad Up";
        case 0x0002: return "Pad Down";
        case 0x0004: return "Pad Left";
        case 0x0008: return "Pad Right";
        case 0x0010: return "Pad Start";
        case 0x0020: return "Pad Back";
        case 0x0040: return "LS Click";
        case 0x0080: return "RS Click";
        case 0x0100: return "Pad LB";
        case 0x0200: return "Pad RB";
        case 0x1000: return "Pad A";
        case 0x2000: return "Pad B";
        case 0x4000: return "Pad X";
        case 0x8000: return "Pad Y";
        default: return "Pad";
        }
    }

    static const char* VkName(int vk)
    {
        static const char* letters[] = {
            "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M",
            "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z"
        };
        if (vk >= 'A' && vk <= 'Z') return letters[vk - 'A'];
        if (vk >= '0' && vk <= '9') {
            static const char* digits[] = { "0", "1", "2", "3", "4", "5", "6", "7", "8", "9" };
            return digits[vk - '0'];
        }
        switch (vk) {
        case VK_SPACE: return "Space";
        case VK_RETURN: return "Enter";
        case VK_TAB: return "Tab";
        case VK_ESCAPE: return "Esc";
        case VK_BACK: return "Backspace";
        case VK_INSERT: return "Insert";
        case VK_DELETE: return "Delete";
        case VK_HOME: return "Home";
        case VK_END: return "End";
        case VK_PRIOR: return "PageUp";
        case VK_NEXT: return "PageDown";
        case VK_LEFT: return "Left";
        case VK_RIGHT: return "Right";
        case VK_UP: return "Up";
        case VK_DOWN: return "Down";
        case VK_OEM_3: return "`";
        case VK_OEM_MINUS: return "-";
        case VK_OEM_PLUS: return "=";
        case VK_OEM_4: return "[";
        case VK_OEM_6: return "]";
        case VK_OEM_5: return "\\";
        case VK_OEM_1: return ";";
        case VK_OEM_7: return "'";
        case VK_OEM_COMMA: return ",";
        case VK_OEM_PERIOD: return ".";
        case VK_OEM_2: return "/";
        default: break;
        }
        if (vk >= VK_F1 && vk <= VK_F12) {
            static const char* fkeys[] = { "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12" };
            return fkeys[vk - VK_F1];
        }
        return "Key";
    }

    const std::string& HotkeyName(int hk)
    {
        static std::string out;
        if (hk == 0) {
            out = "None";
            return out;
        }
        if (hk & 0x10000) {
            out = PadButtonName(hk & 0xFFFF);
            return out;
        }
        out.clear();
        if (hk & 0x20000) out += "Ctrl+";
        if (hk & 0x80000) out += "Alt+";
        if (hk & 0x40000) out += "Shift+";
        out += VkName(hk & 0xFF);
        return out;
    }

    void Hud(const std::string& msg)
    {
        logger::info("{}", msg);
        if (auto* source = RE::ShowHUDMessageEvent::GetEventSource()) {
            RE::ShowHUDMessageEvent ev;
            ev.text = RE::BSFixedString(msg.c_str());
            ev.sound = RE::BSFixedString();
            ev.canThrottle = true;
            ev.isWarning = false;
            source->Notify(ev);
        }
    }
}
