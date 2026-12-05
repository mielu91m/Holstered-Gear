#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

//============= Starfield Engine Helpers =============
namespace SFEngine
{
    struct InventoryEntry
    {
        RE::TESBoundObject*   object{ nullptr };
        RE::ExtraDataList*    extra{ nullptr };
        RE::TBO_InstanceData* instanceData{ nullptr };
        bool                  equipped{ false };
        int                   favorite{ -1 };  // quickkey index 0..11, -1 = not favorite
        std::uint32_t         count{ 0 };
    };

    RE::NiAVObject* Actor3D(RE::TESObjectREFR* a_ref);
    RE::NiAVObject* Player3D();
    RE::NiAVObject* FindNode(RE::NiAVObject* a_root, std::string_view a_name);

    // Like FindNode, but the bone is resolved inside the skeleton that owns the
    // actor's 'Weapon' node. The actor tree can carry a second camera-bound rig
    // with the same bone names, and a display grafted there follows the view.
    RE::NiAVObject* FindSkeletonNode(RE::NiAVObject* a_root, std::string_view a_name);

    // Verbose diagnostics: dumps the actor root, the slot bones and any node
    // the game itself attached for the equipped weapon (class/flags/transform).
    void LogSceneProbe(RE::NiAVObject* a_root);

    // Verbose diagnostics: one node's local/world transform and flags.
    void LogNodeTransform(RE::NiAVObject* a_obj, const char* a_tag);

    // Verbose diagnostics: the subtree the game built under the actor's
    // 'Weapon' node, plus whether OMOD templates are the nodes used there.
    void LogEquippedWeaponProbe(RE::TESObjectREFR* a_ref, RE::TESObjectWEAP* a_weap,
                                RE::ExtraDataList* a_extra);

    // Creates a fresh, unparented copy of a bound object's world model.
    bool CloneModel(RE::TESBoundObject* a_object, RE::NiPointer<RE::NiAVObject>& a_out);

    // Same as CloneModel, but for weapons whose clone is an empty stub it also
    // grafts the OMOD part models onto it. A weapon the engine has already
    // built (the equipped one) clones as a complete model; those are left
    // untouched because every grafted part is a shared model-DB template that
    // the engine needs free when it builds the held weapon.
    // a_parts receives the number of part models that were attached,
    // a_assembled tells whether the clone already carried the whole gun,
    // a_failedParts counts OMOD models the loader refused and a_busyParts
    // counts models another display already holds (a second copy of the same
    // weapon cannot mount the model-DB templates a first display owns).
    bool CloneModelEx(RE::TESBoundObject*     a_object,
                      RE::TBO_InstanceData*  a_instance,
                      RE::ExtraDataList*     a_extra,
                      RE::NiPointer<RE::NiAVObject>& a_out,
                      int*                   a_parts,
                      std::vector<RE::NiPointer<RE::NiAVObject>>* a_attachedParts = nullptr,
                      bool*                  a_assembled = nullptr,
                      int*                   a_failedParts = nullptr,
                      std::vector<std::string>* a_failedPaths = nullptr,
                      int*                   a_busyParts = nullptr);

    // True when at least one of the OMOD model paths can now be loaded as a
    // free (unparented) node. Failed loads return quickly, so this is the
    // cheap way to decide whether rebuilding a display would add parts.
    bool PartModelsAvailable(const std::vector<std::string>& a_paths);

    const char* ModelPath(RE::TESForm* a_form);
    std::string DisplayName(RE::TESForm* a_form);

    // Key currently bound to the weapon draw/holster control in the gameplay
    // context, read from the game's own mapping so remaps are honoured. 0 when
    // no such mapping exists.
    std::uint32_t DrawWeaponKeyCode();

    // Gamepad button mask (EngineInput::g_padMask layout) bound to the same
    // control. 0 when unmapped.
    std::uint32_t DrawWeaponPadMask();

    // True when the engine has attached a held-weapon model under the actor's
    // 'Weapon' node (i.e. the weapon is out and visible). The node only holds
    // the hand IK helpers while the weapon is holstered. The result is cached
    // for a few dozen milliseconds; pass a_fresh to walk the live tree instead.
    bool HeldWeaponModelPresent(bool a_fresh = false);

    // Hides the engine's own weapon model when it sits under a 'weapon' node
    // in the actor tree (spacesuits keep the holstered gun visible there on
    // top of the displays). The touched children keep their original flags so
    // a draw can put them back exactly as the engine left them.
    // Diagnostic: logs renderable nodes that look like weapon geometry outside
    // our slot clones, with their parent chains, so a leftover vanilla copy
    // can be located from the log.
    void LogShownWeaponGeometry();

    // Learns where the engine mounts each OMOD part on the drawn weapon (the
    // connect-point socket transforms) and dumps the tree when verbose. The
    // display graft replays the learned placements, so a weapon shows assembled
    // after it has been drawn once in this session.
    void ProbeHeldWeaponTree(std::uint32_t a_formID);

    // Learns the OMOD socket transforms from the engine's own assembled copy
    // of the weapon: the drawn tree, or the backpack holster copy of a
    // sheathed spacesuit weapon. Returns true when the cache changed.
    bool CaptureHeldPlacements(std::uint32_t a_formID);

    // Restores the socket transforms learned in earlier sessions so displays
    // assemble without drawing every weapon again. Call once after data load.
    void LoadPlacements();

    // Bumped whenever new socket placements are learned for this weapon; a
    // display built with an older revision is out of date.
    std::uint32_t PlacementRevision(std::uint32_t a_formID);

    // Hash of the OMOD part forms this weapon instance carries (embedded plus
    // instance mods). A changed hash means the built display no longer matches.
    std::uint64_t WeaponPartHash(RE::TESBoundObject* a_object, RE::ExtraDataList* a_extra);

    // Model paths of the OMOD parts this weapon instance renders. Two weapons
    // that share a path share the one model-DB template, so a display may only
    // keep that template while the weapon using it is holstered.
    std::vector<std::string> WeaponPartPaths(RE::TESBoundObject* a_object, RE::ExtraDataList* a_extra);

    // Worker-thread-safe scene access: the tick runs on SFSE's task thread
    // while the game may still be rebuilding the actor tree (load screens,
    // equip transitions), so raw node reads can fault. These helpers guard
    // every dereference.
    int  CollectChildPtrs(RE::NiAVObject* a_obj, std::uintptr_t* a_out, int a_max);
    bool GetNodeName(RE::NiAVObject* a_obj, char* a_out, std::size_t a_cap);
    bool ObjectInTree(RE::NiAVObject* a_root, RE::NiAVObject* a_node);
    bool SkeletonReady();
    // Registers a sink on the player's animation graph so weapon draw/sheathe
    // events can be read directly (diagnostic stage: logs the event names).
    void AttachAnimSink();
    // Called from the animation sink on the game thread when the graph reports
    // a weapon draw/sheathe.
    void SetWeaponAnimCallbacks(void (*a_draw)(), void (*a_sheathe)());
    bool GetWorldTransform(RE::NiAVObject* a_obj, RE::NiTransform& a_out);
    bool GetLocalTransform(RE::NiAVObject* a_obj, RE::NiTransform& a_out);
    bool SetLocalTransform(RE::NiAVObject* a_obj, const RE::NiTransform& a_local);

    // True when the subtree carries at least one renderable (shown) geometry,
    // i.e. the display would put something on the screen.
    bool DisplayHasGeometry(RE::NiAVObject* a_root);

    void ReadInventory(RE::TESObjectREFR* a_ref, std::vector<InventoryEntry>& a_out);

    // FormID of the weapon the player has out, resolved from the inventory so
    // callers cannot capture sockets under an unknown/zero key.
    std::uint32_t EquippedWeaponFormID();

    void Show(RE::NiAVObject* a_obj, bool a_on);
    bool IsShown(RE::NiAVObject* a_obj);

    RE::NiMatrix3 EulerXYZ(float a_x, float a_y, float a_z);
}
