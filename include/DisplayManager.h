#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "NpcDisplay.h"
#include "SFEngine.h"
#include "SlotManager.h"

//============= Display Engine =============
namespace Display
{
    struct SlotState
    {
        std::uint32_t                       formID{ 0 };
        RE::NiPointer<RE::NiAVObject>       node;
        // OMOD part models grafted under this clone. Most come from the shared
        // model-DB cache, so they have to be released from the clone before it
        // is destroyed; otherwise their parent pointer dangles and the game can
        // no longer use the template for its own weapon.
        std::vector<RE::NiPointer<RE::NiAVObject>> parts;
        std::uint32_t                       objectFormID{ 0 };
        std::uint64_t                       partHash{ 0 };
        // Socket-placement revision this display was built with. Newly learned
        // part positions bump the weapon's revision and force a rebuild.
        std::uint32_t                       placementRev{ 0 };
        bool                                equipped{ false };
        bool                                weapon{ false };
        // True when the clone carves out of the entity's cached 3D already
        // contains the assembled gun, so no shared OMOD templates were grafted
        // onto it and nothing in this display can block an engine weapon build.
        bool                                assembled{ false };
        // OMOD part models that failed to load; retried a few times because the
        // loader refuses models currently mounted by another actor.
        int                                 partFailures{ 0 };
        int                                 partRetries{ 0 };
        // Paths behind partFailures. A retry first probes these, so a display
        // is only rebuilt when a missing part can actually be added now.
        std::vector<std::string>            partFailPaths;
        // OMOD models this clone actually holds. A display that keeps any
        // template the held weapon also needs stays stowed while it is drawn;
        // one with a disjoint set may go back into the tree even then.
        std::vector<std::string>            partPaths;
        // A stowed display keeps its built nodes but is dismantled out of the
        // skeleton for the short window in which the game builds a weapon of
        // its own from the same model-DB templates.
        bool                                stowed{ false };
        int                                 restoreAttempts{ 0 };
    };

    struct LadderTables
    {
        Slots::LadderSet&   set;
        Slots::Transform*   slotsPA;
        Slots::NpcTableSet* npc;
        Slots::Transform&   Default(int slot) const { return npc ? npc->slots[slot].t : Slots::g_slots[slot].t; }
    };

    extern SlotState               g_state[Slots::MAX_INDEX];
    extern std::recursive_mutex    g_tablesMutex;
    extern std::atomic<bool>       g_dirty;
    extern bool                    g_hideAll;
    extern bool                    g_inPA;
    extern bool                    g_playerInBed;
    extern bool                    g_noBodyArmor;
    extern bool                    g_playerWeaponDrawn;
    extern std::atomic<bool>       g_modFirstPerson;
    extern std::atomic<bool>       g_modThirdPerson;
    extern std::atomic<bool>       g_showFavorites;

    LadderTables      PlayerTables();
    LadderTables      NpcTablesFor(Slots::NpcTableSet& set);
    Npc::WearCtx      PlayerWearCtx();
    Slots::Transform* WeaponAt(const LadderTables& tab, int slot, std::uint32_t weapForm, std::uint32_t ctx);
    Slots::Transform* ActiveTransform(int slot);
    Slots::Transform* ResolveLadder(int slot, std::uint32_t weapForm, const Npc::WearCtx& wear, bool inPA, std::uint32_t paArmorForm);
    Slots::Transform* ResolveNpcLadder(Slots::NpcTableSet& set, int slot, std::uint32_t weapForm, const Npc::WearCtx& wear, bool inPA, std::uint32_t paArmorForm);
    bool              GroupHidden(int slot);
    const Slots::Transform* GroupAnchor(int slot);

    inline void Show(RE::NiAVObject* obj, bool on) { SFEngine::Show(obj, on); }
    void        ApplyTransforms(RE::NiAVObject* obj, const Slots::Transform* group, const Slots::Transform& m);

    void Schedule(std::function<void()> fn, int delayMs);
    std::string SlotNodeName(int slot);

    void Reconcile();
    void RequestReconcile(int delayMs);
    void ReapplySlotTransform(int slot);
    void UpdateVisibilityAll();
    void RetireAll();

    // Dismantles the weapon displays (root and OMOD parts) without destroying
    // them, so a game-side weapon build finds the shared templates free.
    // RestoreWeaponSlots reassembles the cached clones afterwards.
    void StowWeaponSlots();
    void RestoreWeaponSlots();

    void SetHideAll(bool a_hide);
    void SetShowFavorites(bool a_show);
    void SetModThirdPerson(bool a_on);
    bool IsWeaponDrawn();

    bool MenuCaptured();
    void NoteMenu(const char* a_name, bool a_open);
    void OnMenuOpened(const char* a_name);
    void OnMenuClosed(const char* a_name);
    void OnEquipEvent(std::uint32_t a_formID, bool a_equipped);

    // Animation graph events ("weaponDraw"/"weaponSheathe"): the authoritative
    // drawn state, replacing geometry guesses.
    void OnAnimWeaponDrawn();
    void OnAnimWeaponSheathed();

    void RegisterSinks();
    void RegisterEquipSinkOnce();
    void InstallHotkeyPolling();

    void OnPreLoadGame();
    void OnPostLoadGame();

    const char*        PadButtonName(std::uint32_t mask);
    const std::string& HotkeyName(int hk);
    void               Hud(const std::string& msg);
}
