#include <victory_mod_sdk.h>

#include "vehicle_names.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstring>

namespace {

// ---------------------------------------------------------------------------
// Title build 6AF783D4 bindings. See docs/build-6AF783D4.md ("Wallet").
// ---------------------------------------------------------------------------

constexpr size_t expected_image_size = 0x0B06D000;

constexpr uintptr_t world_hour_rva = 0x0AB5CDD0;
constexpr uintptr_t world_minute_rva = 0x0AB5CDD4;

// Pointer to the local player's info object; +0x9C holds the player ped's entity handle.
constexpr uintptr_t local_player_info_rva = 0x0AB56E38;
constexpr uintptr_t player_ped_handle_offset = 0x9C;

// Money is an inventory item (type hash below) held in a per-currency container on the ped.
// Its int64 quantity is the balance. Item layout: +0x18 quantity, +0x38 -> item definition
// whose +0x08 is the type hash.
constexpr uint32_t money_item_hash = 0x7C407083;
constexpr uint32_t cash_currency_hash = 0x96F2DE61;
constexpr uintptr_t item_quantity_offset = 0x18;
constexpr uintptr_t item_definition_offset = 0x38;
constexpr uintptr_t definition_hash_offset = 0x08;

// Game functions (RVAs). All are read-only queries.
constexpr uintptr_t entity_from_handle_rva = 0x050AB0D0;    // entity* (uint32 handle)
constexpr uintptr_t local_bank_rva = 0x00B7C910;            // int64 () - two account currencies
constexpr uintptr_t local_stash_rva = 0x00B7C990;           // int64 ()
constexpr uintptr_t local_cash_rva = 0x00B7C9E0;            // int64 ()
constexpr uintptr_t local_total_rva = 0x00B7CA30;           // int64 ()
constexpr uintptr_t inventory_ready_rva = 0x00129270;       // uint32 (uint32 ped[+0x0C], uint64 ped[+0x10])
constexpr uintptr_t currency_definition_rva = 0x03338D40;   // void* (uint32 currency hash)
constexpr uintptr_t inventory_for_each_rva = 0x02EB7360;    // void (ped, currency definition, callback*)
constexpr uintptr_t item_lookup_rva = 0x02EB6CA0;           // item* (item**, uint16 count, uint32 type, uint32 variant)
constexpr uintptr_t callback_copy16_rva = 0x008D04C0;       // inplace-callback copy (16-byte payload)
constexpr uintptr_t callback_noop_rva = 0x00004380;         // inplace-callback destroy (ret)
// Posts the HUD's "wallet updated" message (lock-free pool + MPSC queue). The title's own
// wallet-changed handler (00B7C840) calls it with the four local balances above.
constexpr uintptr_t wallet_hud_update_rva = 0x00B7CA60;     // void (int64 total, cash, stash, bank)

// The local player info object above is also the player's physical entity. Its matrix at +0x40
// (rows of 16 bytes) is sector-encoded: the position row at +0x70 holds float local x, y, z and
// int16 sector x, y; world = local + sector * 32. A direct write only moves the entity (the map
// arrow); the character controller (entity+0x38) keeps its own sector-encoded matrix at +0x50
// (position row +0x80) and the physics capsule's world-space position at +0x90. Writing all three
// at once is a full teleport; the title streams the destination and lands the player.
constexpr uintptr_t entity_matrix_offset = 0x40;
constexpr uintptr_t entity_position_offset = 0x70;
constexpr uintptr_t entity_controller_offset = 0x38;
constexpr uintptr_t controller_matrix_offset = 0x50;
constexpr uintptr_t controller_position_offset = 0x80;
constexpr uintptr_t controller_capsule_offset = 0x90;
constexpr float sector_size = 32.0f;
// Map waypoint: float x, y and the ground z under it; (0, 0) when none was ever placed.
constexpr uintptr_t waypoint_rva = 0x076CFCE0;
constexpr float teleport_height = 1.0f;

// Vehicles. The vehicle pool (image+0xABBE7D0 -> pool: +0x00 items, +0x08 item size, +0x0C capacity)
// holds 0x100-byte entities laid out like the player: +0x20 model info, +0x40 sector-encoded matrix.
// Vehicle model infos have the vtable below; +0x5C is the registry model id (tag 0x0B | 22-bit
// index) that creation descriptors use. (+0x58 is the asset/streaming id, tag 0x01: not a model id.)
// The title creates vehicles from a creation descriptor: +0x630 model id, +0x634 spawn type,
// +0x650 world matrix (rows of 16 bytes, position row at +0x680). create(desc) returns the vehicle,
// then register(manager, vehicle, desc, -1) queues it into the world and keeps the desc pointer.
constexpr uintptr_t vehicle_pool_rva = 0x0ABBE7D0;
constexpr uintptr_t vehicle_model_info_vtable_rva = 0x063E5DE0;
// Low-detail "dummy" vehicle class: its model may only have its simplified assets resident.
constexpr uintptr_t dummy_vehicle_vtable_rva = 0x066C7160;
constexpr uintptr_t entity_model_info_offset = 0x20;
constexpr uintptr_t model_info_id_offset = 0x5C;
constexpr uintptr_t model_info_type_offset = 0x1DC;
constexpr uintptr_t model_info_name_hash_offset = 0x118; // joaat(model name), key of vehicle_names
// Model registry (0x144E929D0): validity bitmap pointer, model info table pointer, entry stride.
constexpr uintptr_t model_bitmap_rva = 0x076D5CC0;
constexpr uintptr_t model_table_rva = 0x076D5C98;
constexpr uintptr_t model_stride_rva = 0x076D5CA0;
constexpr uintptr_t vehicle_create_rva = 0x02363CB0;     // vehicle* (desc*)
constexpr uintptr_t vehicle_register_rva = 0x00A7E7E0;   // bool (manager*, vehicle*, desc*, int slot)
constexpr uintptr_t vehicle_manager_rva = 0x099AAD30;    // manager* global used by the title's spawner
constexpr uintptr_t frame_tick_rva = 0x03D816C0;         // void (): per-frame player transform sync
constexpr size_t descriptor_size = 0x800;
constexpr uintptr_t descriptor_model_offset = 0x630;
constexpr uintptr_t descriptor_matrix_offset = 0x650;
constexpr uint32_t parked_request_type = 12; // creation request +0x634 for parked (empty) vehicles
constexpr float spawn_distance = 8.0f;
constexpr float spawn_clearance = 5.0f; // never drop a vehicle within this of a recent spawn (overlap asserts)
// Off: create + register never inserts the vehicle into the world, and the title crashes a little
// later. While off, the row is hidden and no vehicle hook is installed.
constexpr bool vehicle_spawn_enabled = false;
// Raise wanted level works, but files a crime of its own into the title's records. Hidden until
// that is better understood.
constexpr bool raise_wanted_enabled = false;

// Weapons are inventory items (kind E68A4A98). The title gives NPCs weapons through loadouts:
// give_loadout(&out, entity, loadout id, reason, 0, 0, callback, callback, callback) looks the
// loadout up (0x1411CF810: record {u32 id, entry pointers at +0x08, u16 count at +0x10}) and lets
// each entry add an item to an inventory transaction. A plain item entry (vtable below, 0x30 bytes)
// names an item preset at +0x1C and the rounds of ammunition at +0x24. We give the player a
// one-entry fake loadout: the lookup hook returns it for our own id, and the gate 0x1404DD0A0,
// which refuses the player's inventory (state C0000003 is not an AI one), is forced open for the
// duration of our own call only. Runs on the frame tick, on the title thread.
constexpr uintptr_t give_loadout_rva = 0x004DD290;
constexpr uintptr_t loadout_gate_rva = 0x004DD0A0;
constexpr uintptr_t loadout_lookup_rva = 0x011CF810;
constexpr uintptr_t loadout_item_entry_vtable_rva = 0x063951D0;
constexpr uint32_t weapon_give_reason = 0x3B8F078A; // the reason the title's own pickups use
constexpr uint32_t weapon_loadout_id = 0xC0FFEE01;  // not a title loadout id
constexpr uint32_t weapon_ammo = 500;              // rounds given with each weapon

// The weapon list is read from the title at runtime, in the game's language:
// - Item definitions: db = *(image+0xABB75A0); db+0x58 -> entries of 0x68 bytes sorted by type,
//   db+0x60 u16 count; entry+0x10 item type hash, entry+0x18 item kind (E68A4A98 = weapon).
// - Item presets: table = *(image+0xAAE38B8); +0x14 u32 count, +0x18 -> u32 offsets from
//   *(image+0xAB83EC0); preset+0x20 its hash, preset+0x28 -> weapon descriptor (+0x20 item type).
// - Display names are keyed by the item type: text_find 0x140C3F5D0(&context, hash, out) takes
//   the text lock and returns a text value (an invalid context selects the current language).
//   Value vtable 0x6501A20: +0x08 -> UTF-8; vtable 0x6501A60: +0x10 -> forms, first form +0x00.
constexpr uintptr_t item_database_rva = 0x0ABB75A0;
constexpr uintptr_t item_preset_table_rva = 0x0AAE38B8;
constexpr uintptr_t metadata_heap_rva = 0x0AB83EC0;
constexpr uintptr_t text_find_rva = 0x00C3F5D0;
constexpr uintptr_t text_value_vtable_rva = 0x06501A20;
constexpr uintptr_t text_forms_vtable_rva = 0x06501A60;
constexpr uint32_t weapon_item_kind = 0xE68A4A98;
constexpr size_t item_entry_size = 0x68;
// Placeholder items of the weapon kind that have no model, stats or wheel icon.
constexpr std::array<uint32_t, 4> placeholder_weapon_types = {0xA13BCF8E, 0xE33BF980, 0x7F0243FE, 0x5595784F};

// God mode. Ped damage entry point (RVA 026D4660): reads the health (0x14062DE50), subtracts the
// damage, sets the "killed" bit 0x04 of result+0x08 when health reaches 0 (or when result+0x08
// has the forced-kill bit 0x40), then writes it through set_health 0x14191D9B0. Health itself is
// stored encrypted (3 entries of 0x44 bytes, rotate/xor per field), so we block the damage call
// for the local player entity instead of rewriting the value.
constexpr uintptr_t ped_damage_rva = 0x026D4660;
// Its only caller, the ped damage event handler (RVA 026D22A0, called once from the thunk 0161DAD0):
// (event, victim = [event+0x20], r8, result, event+0x10, event+0x18, 3 more stack values). Besides
// the two calls above it has three other paths that write health directly (0x14191D850 at
// 026D3384, 026D376F, 026D395B), so this is the hook that blocks every kind of damage. The victim
// is the same object the inner function receives as its entity (both read its handle at +0x9C).
constexpr uintptr_t ped_damage_event_rva = 0x026D22A0;

// Unlimited ammo. A weapon object keeps its counts in 20-byte records at [weapon+0x328] (u16 count
// at +0x330, current record index at +0x338): +0x0C the clip, +0x10 the total. Weapons without the
// record flag (bit 2 of +0x1CB) keep the total as an int16 at +0x31A. The title writes them through
// two setters, (weapon, value, record index or -1 for the current one). [weapon+0x340] is the
// owner entity (the title reads its handle at +0x9C, 0x14042CC10), so the hooks below only hold the
// counts of the local player's weapons: a write that would lower one writes the present value
// instead, and one that raises it (reload, pickup, a given weapon) goes through unchanged.
constexpr uintptr_t weapon_set_clip_rva = 0x00DFA360;   // (weapon*, int clip, int record)
constexpr uintptr_t weapon_set_total_rva = 0x00DFB290;  // (weapon*, int total, int record)
constexpr uintptr_t weapon_flags_offset = 0x11CB;
constexpr uintptr_t weapon_plain_total_offset = 0x31A;
constexpr uintptr_t weapon_records_offset = 0x328;
constexpr uintptr_t weapon_record_count_offset = 0x330;
constexpr uintptr_t weapon_current_record_offset = 0x338;
constexpr uintptr_t weapon_store_offset = 0x348;
constexpr uintptr_t ammo_store_vtable_rva = 0x06396DB0;
constexpr size_t weapon_record_size = 20;
constexpr uintptr_t record_clip_offset = 0x0C;
constexpr uintptr_t record_total_offset = 0x10;

struct code_signature {
    uintptr_t rva;
    std::array<uint8_t, 12> bytes;
};

// Never wanted. 0x04F68B80 maps a ped handle to that ped's crime state (null for anything but a
// ped). The state keeps a wanted score at +0x5F28; 0x009B1440 turns it into a level of 0 to 6 at
// +0x5F2C (thresholds from 0x009B1520), keeps the previous level at +0x5F30 and tells the rest of
// the title when the level changes. 0x03BB4E00 runs every frame for every crime state and copies
// the level to a public block at +0xCC78 (level at +0xCC84), which is what most of the title reads;
// writing that copy does nothing lasting. The state's +0x08 is its entity (low four bits are tags).
constexpr uintptr_t crime_state_rva = 0x04F68B80;       // crime_state* (uint32 ped handle)
constexpr uintptr_t crime_publish_rva = 0x03BB4E00;     // void (public_block*, crime_state*)
constexpr uintptr_t crime_set_level_rva = 0x009B1440;   // void (crime_state*, uint32 stamp)
constexpr uintptr_t crime_entity_offset = 0x08;
constexpr uintptr_t crime_score_offset = 0x5F28;
constexpr uintptr_t crime_level_offset = 0x5F2C;
constexpr uintptr_t crime_stamp_offset = 0x5F34;
constexpr code_signature crime_state_signature = {
    crime_state_rva, {0x89, 0xC8, 0x25, 0x00, 0x00, 0x3E, 0x00, 0x3D, 0x00, 0x00, 0x06, 0x00}};
constexpr code_signature crime_publish_signature = {
    crime_publish_rva, {0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x8B, 0x82}};
constexpr code_signature crime_set_level_signature = {
    crime_set_level_rva, {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE, 0x8B, 0x89}};
// The stars on the HUD do not come from the level alone. A crime first attaches a police incident
// to the state: handles at +0x56F0 and +0x56F4, whose low 17 bits are 0x1FFFF while there is none.
// A watch of the state showed +0x56F4 set when shots were reported and +0x56F0 five seconds later,
// when the star appeared, with score and level still 0. 0x02DC1550 is the title's own full reset of
// a crime state: score, level, the three incident slots, witnesses and timers.
constexpr uintptr_t crime_reset_rva = 0x02DC1550;       // void (crime_state*)
constexpr uintptr_t crime_incident_offset = 0x56F0;
constexpr uintptr_t crime_incident_pending_offset = 0x56F4;
constexpr code_signature crime_reset_signature = {
    crime_reset_rva, {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x31, 0xFF, 0x31, 0xD2, 0x48, 0x89}};
using crime_reset_fn = void (*)(uintptr_t state);
// Set wanted level. 0x009B1520 gives the score at which a level (1 to 6) starts; 0x009B1440 walks
// them from 6 down and takes the first one the score reaches.
constexpr uintptr_t crime_threshold_rva = 0x009B1520;   // int32 (int32 level)
constexpr code_signature crime_threshold_signature = {
    crime_threshold_rva, {0x48, 0x83, 0xEC, 0x28, 0xE8, 0xB7, 0xA7, 0x59, 0x00, 0x48, 0x85, 0xC0}};
using crime_threshold_fn = int32_t (*)(int32_t level);
// The title has a routine of its own that lifts a ped's score to a minimum (0x02DB6770). It files
// a crime of the kind 0xAF074F6D against the ped, adds the missing score to that crime's record,
// writes the score and, when a chase is running, the chase's score too. Set wanted level does the
// same steps with a score of its choosing. The routine is checked whole (FNV-1a of its 0x181
// bytes), which also vouches for the addresses of the calls taken from it.
constexpr uintptr_t crime_raise_rva = 0x02DB6770;
constexpr size_t crime_raise_size = 0x181;
constexpr uint32_t crime_raise_hash = 0x5A9FBACF;
constexpr uint32_t forced_crime_kind = 0xAF074F6D;
constexpr uintptr_t crime_event_construct_rva = 0x05834D60; // void (event*), an event is 0x180 bytes
constexpr uintptr_t crime_event_fill_rva = 0x05750F80;      // void (event*, kind, culprit*, victim*, a, b)
constexpr uintptr_t crime_event_place_rva = 0x04DC3790;     // void (const vec4* in, vec4* out)
constexpr uintptr_t crime_event_send_rva = 0x01DD72B0;      // void (event*, witness*)
constexpr uintptr_t crime_forced_record_rva = 0x05894A90;   // record* (crime_state*), the 0xAF074F6D one
constexpr uintptr_t crime_set_score_rva = 0x01ABE650;       // void (crime_state*, int32 score), clamped
constexpr uintptr_t crime_chase_slot_rva = 0x00081740;      // uint32* (crime_state*, uint32 which)
constexpr uint32_t crime_chase_slot_main = 0x11CA4541;
constexpr uintptr_t chase_from_ref_rva = 0x00E4F370;        // chase* (uint32 ref, bool also_ended)
constexpr uintptr_t chase_set_score_rva = 0x0595D3A0;       // void (chase*, int32 score)
constexpr uintptr_t chase_score_offset = 0xB1F0;
constexpr uintptr_t crime_event_flags_offset = 0xE0;
constexpr uintptr_t crime_event_place_offset = 0x140;
constexpr uintptr_t crime_record_score_offset = 0x158;
constexpr uintptr_t entity_place_offset = 0x70;
using crime_event_construct_fn = void (*)(void* event);
using crime_event_fill_fn = void (*)(void* event, uint32_t kind, uintptr_t culprit, uintptr_t victim, uint64_t a, uint64_t b);
using crime_event_place_fn = void (*)(const void* in, void* out);
using crime_event_send_fn = void (*)(void* event, uintptr_t witness);
using crime_forced_record_fn = uintptr_t (*)(uintptr_t state);
using crime_set_score_fn = void (*)(uintptr_t state, int32_t score);
using crime_chase_slot_fn = uint32_t* (*)(uintptr_t state, uint32_t which);
using chase_from_ref_fn = uintptr_t (*)(uint32_t ref, uint8_t also_ended);
using chase_set_score_fn = void (*)(uintptr_t chase, int32_t score);
// A chase in progress is an object of its own, the police incident the state's +0x56F0 refers to.
// The stars and the face, clothes and gun icons on the HUD follow it: with the player's level at 0
// and every new crime dropped, a chase that had already begun kept its two stars. 0x052FB8A0 turns
// the reference into the incident. 0x02F483A0 looks like the title's own end of a chase: it leaves
// unless 0x02F482D0 allows it, then sets the incident's stage (+0xACA4) to 0, clears its flags and
// marks bit 33 of +0xB240 so it only runs once.
constexpr uintptr_t incident_from_ref_rva = 0x052FB8A0; // incident* (uint32 reference, bool also ended ones)
constexpr uintptr_t incident_end_rva = 0x02F483A0;      // void (incident*)
constexpr uintptr_t incident_stage_offset = 0xACA4;
constexpr uintptr_t incident_flags_offset = 0xB240;
constexpr code_signature incident_from_ref_signature = {
    incident_from_ref_rva, {0x56, 0x48, 0x83, 0xEC, 0x20, 0x81, 0xF9, 0xFF, 0xFF, 0x01, 0x00, 0x74}};
constexpr code_signature incident_end_signature = {
    incident_end_rva, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53}};
using incident_from_ref_fn = uintptr_t (*)(uint32_t reference, uint8_t also_ended);
// An incident can chase the player without the player's crime state referring to it: an officer who
// is attacked opens one on the spot, and with the crime dropped before it reaches the state the
// state stays clean while the HUD shows the incident's star. So the incidents themselves are
// walked. Pool at image+0x0A02CEB8: +0x00 items, +0x08 item size, +0x0C capacity, +0x28 one dword
// per slot, +0x30 the bits a live slot has set. An incident's suspect is the entity handle at
// +0x2A78, resolved by 0x051AD2B0.
constexpr uintptr_t incident_pool_rva = 0x0A02CEB8;
constexpr uintptr_t incident_suspect_offset = 0x2A78;
constexpr uintptr_t suspect_entity_rva = 0x051AD2B0; // entity* (uint32 handle)
constexpr code_signature suspect_entity_signature = {
    suspect_entity_rva, {0x89, 0xCA, 0x81, 0xE2, 0xFF, 0xFF, 0x01, 0x00, 0x81, 0xFA, 0xFF, 0xFF}};
using suspect_entity_fn = uintptr_t (*)(uint32_t handle);
// The hollow star with nothing else on the HUD is a third thing again: the pursuit status at
// +0x5F84 of the crime state, raised to 3 when an officer has the player in sight (the officers are
// listed from +0x5F90, count at +0x5F8C). A watch showed it go 0 -> 3 with score, level and
// incident all untouched and no incident naming the player. 0x00E4F470 only ever raises it;
// 0x009B1BA0 is the title's own way of clearing it.
constexpr uintptr_t pursuit_status_offset = 0x5F84;
constexpr uintptr_t pursuit_raise_rva = 0x00E4F470; // void (crime_state*, int status, officer*, bool notify)
constexpr uintptr_t pursuit_clear_rva = 0x009B1BA0; // void (crime_state*, bool notify)
constexpr code_signature pursuit_raise_signature = {
    pursuit_raise_rva, {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81}};
constexpr code_signature pursuit_clear_signature = {
    pursuit_clear_rva, {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0x18, 0x01, 0x00, 0x00}};
using pursuit_raise_fn = void (*)(uintptr_t state, int32_t status, uintptr_t officer, uint8_t notify);
using pursuit_clear_fn = void (*)(uintptr_t state, uint8_t notify);
using incident_end_fn = void (*)(uintptr_t incident);
// 0x030170D0 is where a crime comes into being: (crime definition, the entity that committed it,
// two ints, two pointers and a byte on the stack). A trace of the player's crime queues put it at
// the top of the chain that runs when shots are fired; eleven places in the title call it. Leaving
// it early for the local player means no crime event, so no witnesses, report or police response.
constexpr uintptr_t crime_commit_rva = 0x030170D0;
constexpr code_signature crime_commit_signature = {
    crime_commit_rva, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53}};
using crime_commit_fn = uintptr_t (*)(uintptr_t crime, uintptr_t culprit, uint32_t a3, uint32_t a4,
    uintptr_t a5, uintptr_t a6, uint8_t a7);
// 0x01DD72B0 hands a finished crime event to the crime state of whoever committed it and ends by
// jumping to 0x02DC30C0 (state, event, witness), which files the crime in that state's queue.
// Crimes against the police reach it without passing 0x030170D0 (through 0x05BDC030, an officer's
// own reaction), which is how shooting a patrol car still gave stars. The hook sits on 0x02DC30C0,
// where the state is in hand: the event's +0x100 is a pool slot reference, not the entity handle,
// so a first try that compared it with the player's handle on 0x01DD72B0 dropped nothing.
constexpr uintptr_t crime_deliver_rva = 0x02DC30C0; // void (crime_state*, crime_event*, witness*)
constexpr code_signature crime_deliver_signature = {
    crime_deliver_rva, {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x38}};
using crime_deliver_fn = void (*)(uintptr_t state, uintptr_t event, uintptr_t witness);
using crime_state_fn = uintptr_t (*)(uint32_t handle);
using crime_publish_fn = void (*)(uintptr_t block, uintptr_t state);
using crime_set_level_fn = void (*)(uintptr_t state, uint32_t stamp);

constexpr code_signature weapon_set_clip_signature = {
    weapon_set_clip_rva, {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28}};
constexpr code_signature weapon_set_total_signature = {
    weapon_set_total_rva, {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x78}};

// Both start with the same register pushes; the RVA is what pins them to this build.
constexpr code_signature ped_damage_signature = {
    ped_damage_rva, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53}};
constexpr code_signature ped_damage_event_signature = {
    ped_damage_event_rva, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53}};

// First bytes of every function called above, read from the title executable.
// RIP-relative displacements are position independent, so these match in memory.
// Hook targets and spawn calls, validated separately so money keeps working if these drift.
constexpr std::array<code_signature, 3> vehicle_signatures = {{
    {vehicle_create_rva, {0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE, 0xE8, 0xD3, 0xFF, 0xFF}},
    {vehicle_register_rva, {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x4C, 0x89, 0xC3, 0x48, 0x89}},
    {frame_tick_rva, {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x35, 0x82, 0x59}},
}};

constexpr std::array<code_signature, 5> weapon_signatures = {{
    {text_find_rva, {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x4C, 0x8D, 0x35}},
    {give_loadout_rva, {0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x53}},
    {loadout_gate_rva, {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x01, 0x48, 0x89, 0xCF}},
    {loadout_lookup_rva, {0x56, 0x57, 0x48, 0x83, 0xEC, 0x38, 0x85, 0xC9, 0x74, 0x53, 0x48, 0x8D}},
    {frame_tick_rva, {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x35, 0x82, 0x59}},
}};

constexpr std::array<code_signature, 12> signatures = {{
    {wallet_hud_update_rva, {0x48, 0x83, 0xEC, 0x48, 0x48, 0x8D, 0x44, 0x24, 0x40, 0x4C, 0x8D, 0x5C}},
    {entity_from_handle_rva, {0x48, 0x83, 0xEC, 0x28, 0xE8, 0x17, 0x00, 0x00, 0x00, 0x48, 0x85, 0xC0}},
    {local_bank_rva, {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x05, 0x1D, 0xA5, 0xFD, 0x09, 0x48}},
    {local_stash_rva, {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x05, 0x9D, 0xA4, 0xFD, 0x09, 0x48}},
    {local_cash_rva, {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x05, 0x4D, 0xA4, 0xFD, 0x09, 0x48}},
    {local_total_rva, {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x05, 0xFD, 0xA3, 0xFD, 0x09, 0x48}},
    {inventory_ready_rva, {0x48, 0x89, 0xD0, 0x48, 0x85, 0xD2, 0x74, 0x0A, 0x89, 0xCA, 0x48, 0x89}},
    {currency_definition_rva, {0x56, 0x48, 0x8B, 0x05, 0x58, 0xE8, 0x87, 0x07, 0x48, 0x85, 0xC0, 0x74}},
    {inventory_for_each_rva, {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00}},
    {item_lookup_rva, {0x56, 0x57, 0x66, 0x85, 0xD2, 0x74, 0x6D, 0x0F, 0xB7, 0xD2, 0xC1, 0xE2}},
    {callback_copy16_rva, {0x48, 0x85, 0xC9, 0x74, 0x08, 0xC5, 0xF8, 0x10, 0x02, 0xC5, 0xF8, 0x11}},
    {callback_noop_rva, {0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC}},
}};

using entity_from_handle_fn = uintptr_t(__fastcall*)(uint32_t handle);
using balance_fn = int64_t(__fastcall*)();
using inventory_ready_fn = uint32_t(__fastcall*)(uint32_t id, uint64_t storage);
using currency_definition_fn = void*(__fastcall*)(uint32_t currency_hash);
using inventory_for_each_fn = void(__fastcall*)(uintptr_t owner, void* currency_definition, void* callback);
using item_lookup_fn = uintptr_t(__fastcall*)(uintptr_t items, uint16_t count, uint32_t type_hash, uint32_t variant);
using wallet_hud_update_fn = void(__fastcall*)(int64_t total, int64_t cash, int64_t stash, int64_t bank);
using vehicle_create_fn = uintptr_t(__fastcall*)(void* descriptor);
using vehicle_register_fn = uint8_t(__fastcall*)(void* manager, uintptr_t vehicle, void* descriptor, int32_t slot);
using frame_tick_fn = void(__fastcall*)();
// (context, entity, damage, result, then 5 stack arguments the title reads at rsp+0x28..0x48).
using ped_damage_fn = void(__fastcall*)(uintptr_t context, uintptr_t entity, float damage, uintptr_t result,
    uintptr_t arg5, uintptr_t arg6, uintptr_t arg7, uintptr_t arg8, uintptr_t arg9);
// (event, victim, r8, result, then the 5 stack values the thunk stores at rsp+0x20..0x40). No float
// register arguments: the thunk only uses xmm0/xmm1 to copy event fields onto the stack.
using ped_damage_event_fn = void(__fastcall*)(uintptr_t event, uintptr_t victim, uintptr_t arg3, uintptr_t result,
    uintptr_t arg5, uintptr_t arg6, uintptr_t arg7, uintptr_t arg8, uintptr_t arg9);

// The title's inplace callback object: a 0x50-byte buffer whose payload starts at the first
// 16-byte boundary, followed by invoke/copy/destroy pointers. invoke(payload, element, variant)
// returns nonzero to continue iterating.
#pragma warning(push)
#pragma warning(disable : 4324) // padded to its 16-byte alignment on purpose
struct alignas(16) game_callback {
    void* payload[10];
    void* invoke;
    void* copy;
    void* destroy;
};
#pragma warning(pop)
static_assert(offsetof(game_callback, invoke) == 0x50);
static_assert(offsetof(game_callback, destroy) == 0x60);

struct money_scan {
    item_lookup_fn lookup;
    uint32_t count;
    std::array<uintptr_t, 8> items;
};

constexpr int64_t max_cash = 2000000000LL; // stay clear of any 32-bit HUD arithmetic
constexpr int money_step_small = 1000;
constexpr int money_step_large = 100000;
constexpr int money_amount_max = 1000000000;

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

const victory_mod_host_api* host_api = nullptr;
uintptr_t image_base = 0;
bool image_checked = false;
bool image_supported = false;
bool money_bound = false;
bool money_faulted = false;
bool world_clock_bound = false;
float bind_retry_timer = 0.0f;

bool menu_open = false;
size_t selected_item = 0;
int world_hour = 12;
int money_amount = 10000;

struct world_position {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};
world_position player_position;
bool player_position_valid = false;

struct balances {
    bool valid = false;
    int64_t cash = 0;
    int64_t bank = 0;
    int64_t stash = 0;
};
balances wallet;
float wallet_refresh_timer = 0.0f;

enum class tone { info, good, bad };
char status[200] = "Waiting for the title image";
tone status_tone = tone::info;
float status_age = 0.0f;

float repeat_timer = 0.0f;
int repeat_direction = 0;

// Vehicle spawning state. Spawns run on the title's update thread inside the frame-tick hook.
struct loaded_model {
    uintptr_t info;
    uint32_t id;
    uint32_t type;
    const char* name; // nullptr when the title has no display name for it
};

const char* vehicle_display_name(uint32_t hash) {
    const vehicle_name* begin = std::begin(vehicle_names);
    const vehicle_name* end = std::end(vehicle_names);
    const vehicle_name* it = std::lower_bound(begin, end, hash,
        [](const vehicle_name& entry, uint32_t key) { return entry.hash < key; });
    return it != end && it->hash == hash ? it->text : nullptr;
}
std::array<loaded_model, 64> loaded_models{};
size_t loaded_model_count = 0;
size_t selected_model = 0;
float models_refresh_timer = 0.0f;

bool vehicles_bound = false;
int spawn_faults = 0;
vehicle_create_fn original_vehicle_create = nullptr;
frame_tick_fn original_frame_tick = nullptr;
// Per-model cache of genuine parked-car requests (type 12): spawning model X reuses the title's own
// descriptor for X, so nothing sized for another model leaks in. Guarded by template_lock.
struct model_template {
    uint32_t model_id; // 0 = unused slot
    uint8_t bytes[descriptor_size]; // copied into an aligned spawn buffer before use
    // Deep copies of the request's heap arrays (the originals are freed once the title used them):
    // +0xCC count / +0xD0 pointer to 4-byte entries, +0x144 count / +0x148 pointer to 8-byte entries.
    uint32_t array_d0[256];
    uint64_t array_148[512];
};
std::array<model_template, 96> model_templates{};
size_t model_template_count = 0;
std::atomic<bool> template_ready{false};
std::array<std::atomic<uint32_t>, 32> request_type_counts{}; // creation requests seen, by +0x634 type
// register() keeps a pointer to the descriptor, so each spawn gets its own long-lived buffer.
struct alignas(16) descriptor_buffer {
    uint8_t bytes[descriptor_size];
};
std::array<descriptor_buffer, 16> spawn_descriptors{};
size_t next_descriptor = 0;
std::atomic<bool> spawn_pending{false};
std::atomic<uint32_t> spawn_model_id{0};
std::atomic<int> spawn_result{0}; // 0 idle, 1 spawned, 2 refused, 3 fault, 4 no player, 5 spot taken
std::atomic<uintptr_t> spawned_vehicle{0};
thread_local bool inside_our_spawn = false;
// Spots of recent spawns (title thread only) and the last placement diagnostic.
std::array<world_position, 8> recent_spawns{};
size_t recent_spawn_count = 0;
size_t next_recent_spawn = 0;
std::atomic<bool> spawned_at_valid{false};
world_position spawned_at{};
world_position spawn_target{};

bool ammo_bound = false;
bool wanted_bound = false;
std::atomic<bool> never_wanted{false};
// "Hide Face and Clothes from Cops": the first Never wanted, kept as it was when the user found
// that with it on the police description of the player keeps only the gun. Never wanted started
// as a copy of it and is the one that gets changed from here on.
std::atomic<bool> hide_identity{false};
std::atomic<uint32_t> hide_cleared{0};
std::atomic<uint32_t> hide_blocked{0};
uint32_t hide_reset_wait = 0; // title thread only
int32_t wanted_level_now = -1;   // -1: not readable (no player yet)
int32_t wanted_score_now = -1;
// The Wanted row: one setting out of three. The two cheats behind it keep their own switches
// (hide_identity, never_wanted); the row is the only thing that sets them, never both.
enum class wanted_setting : int {
    normal,
    unidentified,
    never,
};
wanted_setting wanted_now = wanted_setting::normal;
constexpr const char* wanted_setting_descriptions[3] = {
    "The police behave as the game intends.",
    "Cops who see you still give you stars and can report your gun. They never learn your face or clothes.",
    "Crimes are not filed; a running chase ends. A watching cop still gives one blinking star. Heat zones stay.",
};
// True while the police are after the player or know them where they stand: a level or score, a
// chase attached, an officer's sighting, or a heat zone that recognises them (bit 3 of +0xCC8D).
bool wanted_police_engaged = false;
// Set wanted level: the menu thread asks, the title thread does it at the player's next publish.
constexpr int wanted_level_max = 5; // the score is capped just under what level 6 asks for
bool wanted_level_bound = false;
int wanted_level_choice = 1;
std::atomic<int> wanted_level_request{-1};
std::atomic<int> wanted_level_outcome{0}; // 0 nothing to report, 1 done, 2 no score for it, 3 already there
std::atomic<int> wanted_level_score{0};
std::atomic<int> wanted_level_filed{0}; // 0 no crime was needed, 1 filed, 2 filed but no record came of it
std::atomic<int> wanted_level_chase{0}; // a chase was running and got the score too
std::atomic<uint32_t> wanted_cleared{0};
crime_publish_fn original_crime_publish = nullptr;
crime_set_level_fn original_crime_set_level = nullptr;
bool chase_end_bound = false;
uint32_t chase_end_tries = 0; // title thread only
std::atomic<uint32_t> chases_ended{0};
std::atomic<uint32_t> chase_end_refused{0};
// Last attempt, for the log: stage and flags before and after.
std::atomic<uint32_t> chase_note_serial{0};
std::atomic<uint32_t> chase_note_stage_before{0};
std::atomic<uint32_t> chase_note_stage_after{0};
std::atomic<uint64_t> chase_note_flags_before{0};
std::atomic<uint64_t> chase_note_flags_after{0};
uint32_t chase_note_logged = 0;
bool chase_sweep_bound = false;
bool pursuit_bound = false;
pursuit_raise_fn original_pursuit_raise = nullptr;
std::atomic<uint32_t> sightings_dropped{0};
std::atomic<uint32_t> sightings_cleared{0};
uint32_t chase_sweep_wait = 0; // title thread only
std::atomic<uint32_t> chase_sweep_found{0};
uint32_t wanted_reset_wait = 0; // title thread only
std::atomic<uint32_t> wanted_blocked{0};
int32_t wanted_last_logged = -2;
std::atomic<bool> unlimited_ammo{false};
// Jam their guns: the reverse of unlimited ammo. Every ammo write for a weapon that is not the
// player's becomes 0, so a gun runs dry with its next shot and a reload puts nothing in.
std::atomic<bool> jam_guns{false};
std::atomic<uint32_t> ammo_jammed{0};
std::atomic<uint32_t> ammo_held{0};      // writes that would have lowered one of the player's counts
std::atomic<uint32_t> ammo_seen{0};      // setter calls seen while on (any weapon)
// The player's ped, kept by the menu thread for the hooks on the title thread.
std::atomic<uintptr_t> cached_player_ped{0};
float ammo_ped_timer = 0.0f;
using weapon_set_fn = uintptr_t(__fastcall*)(uintptr_t weapon, int32_t value, int32_t record);
weapon_set_fn original_weapon_set_clip = nullptr;
weapon_set_fn original_weapon_set_total = nullptr;

bool god_mode_bound = false;
bool god_event_hooked = false; // outer hook in place (covers every path); the inner one is a fallback
std::atomic<bool> god_mode{false};
std::atomic<uint32_t> damage_blocked{0};
// Test diagnostics: every damage event seen while god mode is on, and the last victim that did not
// match the player (if hits keep landing with 0 blocked, this tells whether the match is wrong).
std::atomic<uint32_t> damage_seen{0};
std::atomic<uintptr_t> last_other_victim{0};
std::atomic<uint32_t> last_other_handle{0};
ped_damage_fn original_ped_damage = nullptr;
ped_damage_event_fn original_ped_damage_event = nullptr;

using give_loadout_fn = uintptr_t(__fastcall*)(uint32_t* out, uintptr_t entity, uint32_t loadout, uint32_t reason,
    uint8_t flag5, uint8_t flag6, void* callback7, void* callback8, void* callback9);
using loadout_gate_fn = uint8_t(__fastcall*)(uintptr_t owner);
using loadout_lookup_fn = uintptr_t(__fastcall*)(uint32_t id);

using text_find_fn = uintptr_t(__fastcall*)(uint64_t* context, uint32_t hash, void* out);

struct catalog_weapon {
    uint32_t type;
    uint32_t preset;
    char name[64]; // UTF-8, the game's language
};

bool weapons_bound = false;
size_t selected_weapon = 0;
std::array<catalog_weapon, 192> weapon_catalog{};
size_t weapon_count = 0; // 0 until the catalog was read in game
float weapon_catalog_timer = 0.0f;
std::atomic<uint32_t> weapon_request{0}; // catalog index + 1 to give on the next frame tick
std::atomic<int> weapon_result{0};       // 0 idle, 1 given, 2 fault, 3 no player
std::atomic<uint32_t> weapon_result_index{0};
loadout_gate_fn original_loadout_gate = nullptr;
loadout_lookup_fn original_loadout_lookup = nullptr;
thread_local bool giving_weapon = false;

// The one-entry loadout handed to give_loadout. Written on the title thread right before the call.
#pragma warning(push)
#pragma warning(disable : 4324) // padded to its 16-byte alignment on purpose
struct alignas(16) weapon_loadout {
    uint8_t entry[0x30];   // item entry: +0x00 vtable, +0x1C preset hash
    uintptr_t entries[1];  // -> entry
    uint32_t id;           // the loadout record starts here: +0x00 id
    uint32_t pad0;
    uintptr_t entry_list;  // +0x08 entry pointers
    uint16_t entry_count;  // +0x10
    uint16_t pad1;
    uint32_t pad2;
};
// give_loadout's three inplace callbacks, left empty (as the title's own NPC give does).
struct alignas(16) empty_callbacks {
    uint8_t big[0x70];
    uint8_t first[0x40];
    uint8_t second[0x40];
};
#pragma warning(pop)
weapon_loadout weapon_give{};

// Each row runs its action on Enter; rows with a value change it with Left/Right.
enum class action {
    teleport,
    god_mode,
    unlimited_ammo,
    jam_guns,
    wanted_mode,
    set_wanted_level,
    add_money,
    give_weapon,
    spawn_vehicle,
    set_world_time,
};

struct menu_item {
    const char* label;
    action invoke;
    bool adjustable;
    const char* description; // shown under the rows while this row is selected
};

enum item_index : size_t {
    idx_teleport,
    idx_god,
    idx_ammo,
    idx_jam,
    idx_wanted,
    idx_wanted_level,
    idx_money,
    idx_weapon,
    idx_spawn,
    idx_time,
    idx_count,
};

constexpr std::array<menu_item, idx_count> items = {{
    {"Teleport to waypoint", action::teleport, false, "Moves you to the waypoint placed on the map."},
    {"God mode", action::god_mode, false, "You take no damage. A vehicle you are in can still be damaged."},
    {"Unlimited ammo", action::unlimited_ammo, false, "Your own weapons stop counting down. Nobody else is affected."},
    {"Jam their guns", action::jam_guns, false,
        "Everyone else's gun runs dry after its next shot, and reloading does not help. Yours are not affected."},
    {"Wanted", action::wanted_mode, true, "The police behave as the game intends."},
    {"Raise wanted level", action::set_wanted_level, true,
        "Raises you to the chosen number of stars. It never lowers them. The Wanted row must be on Normal."},
    {"Add money", action::add_money, true, "Adds the chosen amount to your cash. Missions may reject unbelievable sums."},
    {"Give weapon", action::give_weapon, true, "Gives you the chosen weapon."},
    {"Spawn vehicle", action::spawn_vehicle, true, "Spawns the chosen vehicle next to you."},
    {"Set time", action::set_world_time, true, "Sets the world clock to the chosen hour."},
}};

bool row_visible(size_t index) {
    return (index != idx_spawn || vehicle_spawn_enabled) && (index != idx_wanted_level || raise_wanted_enabled);
}

size_t visible_row_count() {
    size_t count = 0;
    for (size_t index = 0; index < items.size(); ++index) {
        count += row_visible(index) ? 1 : 0;
    }
    return count;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

template <typename T>
T title_function(uintptr_t rva) {
    return reinterpret_cast<T>(image_base + rva);
}

bool frame_has_input(const victory_mod_frame* frame) {
    constexpr size_t required = offsetof(victory_mod_frame, key_pressed) + sizeof(frame->key_pressed);
    return frame->struct_size >= required && frame->key_down && frame->key_pressed;
}

void draw_text(const victory_mod_frame* frame, float x, float y, float size, uint32_t color, const char* text) {
    frame->draw_text(x + 2.0f, y + 2.0f, size, 0x000000D8, text);
    frame->draw_text(x, y, size, color, text);
}

void set_status(tone kind, const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::vsnprintf(status, sizeof(status), format, args);
    va_end(args);
    status_tone = kind;
    status_age = 0.0f;
    if (host_api) {
        host_api->log(kind == tone::bad ? VICTORY_MOD_LOG_WARNING : VICTORY_MOD_LOG_INFO, status);
    }
}

void log_line(const char* format, ...) {
    if (!host_api) {
        return;
    }
    char line[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    host_api->log(VICTORY_MOD_LOG_INFO, line);
}

// "$1,234,567" (or "-$1,234").
void format_money(char* out, size_t size, int64_t value) {
    char digits[32];
    const bool negative = value < 0;
    const uint64_t magnitude = negative ? 0ULL - static_cast<uint64_t>(value) : static_cast<uint64_t>(value);
    std::snprintf(digits, sizeof(digits), "%llu", static_cast<unsigned long long>(magnitude));
    const size_t length = std::strlen(digits);
    char grouped[48];
    size_t cursor = 0;
    for (size_t i = 0; i < length; ++i) {
        if (i != 0 && (length - i) % 3 == 0) {
            grouped[cursor++] = ',';
        }
        grouped[cursor++] = digits[i];
    }
    grouped[cursor] = '\0';
    std::snprintf(out, size, "%s$%s", negative ? "-" : "", grouped);
}

bool plausible_balance(int64_t value) {
    return value >= 0 && value <= 1000000000000LL;
}

// ---------------------------------------------------------------------------
// Guarded calls into title code. Functions using __try hold no C++ objects.
// ---------------------------------------------------------------------------

bool guarded_balance(uintptr_t rva, int64_t* out) {
    __try {
        *out = title_function<balance_fn>(rva)();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool guarded_wallet_hud_update(int64_t total, int64_t cash, int64_t stash, int64_t bank) {
    __try {
        title_function<wallet_hud_update_fn>(wallet_hud_update_rva)(total, cash, stash, bank);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool guarded_entity(uint32_t handle, uintptr_t* out) {
    __try {
        *out = title_function<entity_from_handle_fn>(entity_from_handle_rva)(handle);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint32_t __fastcall collect_money_item(void* payload, uintptr_t element, uint32_t variant) {
    auto* scan = *static_cast<money_scan**>(payload);
    const uintptr_t list = *reinterpret_cast<const uintptr_t*>(element + 0x08);
    const uint16_t count = *reinterpret_cast<const uint16_t*>(element + 0x10);
    const uintptr_t item = scan->lookup(list, count, money_item_hash, variant);
    if (item && scan->count < scan->items.size()) {
        scan->items[scan->count++] = item;
    }
    return 1;
}

// Mirrors the title's balance getter (RVA 00B1EF00) but collects the item pointers it would sum.
// Returns 0 on success, 1 if the inventory is not ready, 2 if the currency is unknown, 3 on fault.
int guarded_collect_money(uintptr_t ped, uint32_t currency, money_scan* scan) {
    __try {
        const uint32_t id = *reinterpret_cast<const uint32_t*>(ped + 0x0C);
        const uint64_t storage = *reinterpret_cast<const uint64_t*>(ped + 0x10);
        if (!title_function<inventory_ready_fn>(inventory_ready_rva)(id, storage)) {
            return 1;
        }
        void* definition = title_function<currency_definition_fn>(currency_definition_rva)(currency);
        if (!definition) {
            return 2;
        }
        game_callback callback{};
        callback.payload[0] = scan;
        callback.invoke = reinterpret_cast<void*>(&collect_money_item);
        callback.copy = reinterpret_cast<void*>(image_base + callback_copy16_rva);
        callback.destroy = reinterpret_cast<void*>(image_base + callback_noop_rva);
        title_function<inventory_for_each_fn>(inventory_for_each_rva)(ped, definition, &callback);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 3;
    }
}

// ---------------------------------------------------------------------------
// Bindings
// ---------------------------------------------------------------------------

bool bind_vehicles();
bool bind_weapons();
bool bind_god_mode();
bool bind_ammo();
bool bind_wanted();
bool signature_matches(const code_signature& signature);

bool validate_signatures() {
    for (const auto& signature : signatures) {
        std::array<uint8_t, 12> actual{};
        if (!host_api->read_memory(image_base + signature.rva, actual.data(), actual.size()) ||
            actual != signature.bytes) {
            log_line("Cheat Menu: code signature mismatch at RVA %08llX", static_cast<unsigned long long>(signature.rva));
            return false;
        }
    }
    return true;
}

void try_bind(float delta) {
    if (image_checked && (!image_supported || world_clock_bound)) {
        return;
    }
    bind_retry_timer -= delta;
    if (bind_retry_timer > 0.0f) {
        return;
    }
    bind_retry_timer = 1.0f; // module snapshots are expensive; retry once a second

    if (!image_checked) {
        const uintptr_t candidate = host_api->title_base();
        if (!candidate) {
            return;
        }
        const size_t size = host_api->title_size();
        image_base = candidate;
        image_checked = true;
        if (size != expected_image_size) {
            set_status(tone::bad, "Unsupported title build (image size %08zX); all cheats locked", size);
            return;
        }
        image_supported = true;
        god_mode_bound = bind_god_mode();
        ammo_bound = bind_ammo();
        wanted_bound = bind_wanted();
        vehicles_bound = vehicle_spawn_enabled && bind_vehicles();
        weapons_bound = bind_weapons();
        money_bound = validate_signatures();
        if (money_bound) {
            log_line("Cheat Menu: wallet bindings validated (base %p)", reinterpret_cast<void*>(image_base));
            set_status(tone::good, "Money ready. World clock waiting for the title");
        } else {
            set_status(tone::bad, "Money locked: wallet code does not match build 6AF783D4");
        }
    }

    if (!world_clock_bound) {
        std::array<uint32_t, 2> clock{};
        if (host_api->read_memory(image_base + world_hour_rva, clock.data(), sizeof(clock)) &&
            clock[0] < 24 && clock[1] < 60) {
            world_hour = static_cast<int>(clock[0]);
            world_clock_bound = true;
            log_line("Cheat Menu: world clock bound (%02u:%02u)", clock[0], clock[1]);
        }
    }
}

uintptr_t local_player_ped() {
    uintptr_t info = 0;
    if (!host_api->read_memory(image_base + local_player_info_rva, &info, sizeof(info)) || !info) {
        return 0;
    }
    uint32_t handle = 0;
    if (!host_api->read_memory(info + player_ped_handle_offset, &handle, sizeof(handle)) || !handle) {
        return 0;
    }
    uintptr_t ped = 0;
    if (!guarded_entity(handle, &ped)) {
        return 0;
    }
    return ped;
}

// Reads a sector-encoded matrix (rotation rows must be unit length) and returns its world position.
bool read_matrix_world(uintptr_t matrix, world_position* out) {
    std::array<float, 16> m{};
    if (!host_api->read_memory(matrix, m.data(), sizeof(m))) {
        return false;
    }
    for (int row = 0; row < 3; ++row) {
        const float* r = &m[static_cast<size_t>(row) * 4];
        const float length = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
        if (!(length > 0.95f && length < 1.05f)) {
            return false;
        }
    }
    int16_t sectors[2]{};
    std::memcpy(sectors, &m[15], sizeof(sectors));
    out->x = m[12] + static_cast<float>(sectors[0]) * sector_size;
    out->y = m[13] + static_cast<float>(sectors[1]) * sector_size;
    out->z = m[14];
    return true;
}

bool local_player_body(uintptr_t* entity, uintptr_t* controller) {
    if (!image_supported) {
        return false;
    }
    if (!host_api->read_memory(image_base + local_player_info_rva, entity, sizeof(*entity)) || !*entity) {
        return false;
    }
    return host_api->read_memory(*entity + entity_controller_offset, controller, sizeof(*controller)) && *controller;
}

void refresh_player_position() {
    uintptr_t entity = 0;
    uintptr_t controller = 0;
    player_position_valid = local_player_body(&entity, &controller) &&
        read_matrix_world(entity + entity_matrix_offset, &player_position);
}

// ---------------------------------------------------------------------------
// Vehicle spawning (hooks run on title threads; they never touch the status line)
// ---------------------------------------------------------------------------

std::atomic<bool> template_lock{false};

void lock_template() {
    while (template_lock.exchange(true, std::memory_order_acquire)) {
        YieldProcessor();
    }
}

void unlock_template() {
    template_lock.store(false, std::memory_order_release);
}

// Runs whenever the title creates a vehicle. Keeps a copy of the latest parked-car request
// descriptor (type 12: empty, stationary vehicle) as the template for instant spawns.
uintptr_t __fastcall vehicle_create_detour(void* descriptor) {
    if (!inside_our_spawn && descriptor && host_api) {
        uint32_t request_type = 0;
        std::memcpy(&request_type, static_cast<uint8_t*>(descriptor) + 0x634, sizeof(request_type));
        if (request_type < request_type_counts.size()) {
            request_type_counts[request_type].fetch_add(1, std::memory_order_relaxed);
        }
        if (request_type == parked_request_type) {
            static thread_local std::array<uint8_t, descriptor_size> scratch{};
            if (host_api->read_memory(reinterpret_cast<uintptr_t>(descriptor), scratch.data(), scratch.size())) {
                uint32_t model_id = 0;
                std::memcpy(&model_id, scratch.data() + descriptor_model_offset, sizeof(model_id));
                lock_template();
                size_t slot = model_template_count;
                for (size_t i = 0; i < model_template_count; ++i) {
                    if (model_templates[i].model_id == model_id) {
                        slot = i; // refresh with the newest request for this model
                    }
                }
                uint32_t count_d0 = 0;
                uint32_t count_148 = 0;
                uintptr_t ptr_d0 = 0;
                uintptr_t ptr_148 = 0;
                std::memcpy(&count_d0, scratch.data() + 0xCC, sizeof(count_d0));
                std::memcpy(&ptr_d0, scratch.data() + 0xD0, sizeof(ptr_d0));
                std::memcpy(&count_148, scratch.data() + 0x144, sizeof(count_148));
                std::memcpy(&ptr_148, scratch.data() + 0x148, sizeof(ptr_148));
                const bool arrays_fit = count_d0 <= 256 && count_148 <= 512;
                if (slot < model_templates.size() && model_id && arrays_fit) {
                    model_template& t = model_templates[slot];
                    const bool copied =
                        (!count_d0 || (ptr_d0 && host_api->read_memory(ptr_d0, t.array_d0, count_d0 * 4ULL))) &&
                        (!count_148 || (ptr_148 && host_api->read_memory(ptr_148, t.array_148, count_148 * 8ULL)));
                    if (copied) {
                        t.model_id = model_id;
                        std::memcpy(t.bytes, scratch.data(), scratch.size());
                        const uintptr_t own_d0 = count_d0 ? reinterpret_cast<uintptr_t>(t.array_d0) : 0;
                        const uintptr_t own_148 = count_148 ? reinterpret_cast<uintptr_t>(t.array_148) : 0;
                        std::memcpy(t.bytes + 0xD0, &own_d0, sizeof(own_d0));
                        std::memcpy(t.bytes + 0x148, &own_148, sizeof(own_148));
                        model_template_count = (std::max)(model_template_count, slot + 1);
                    }
                }
                unlock_template();
                template_ready.store(true, std::memory_order_release);
            }
        }
    }
    return original_vehicle_create(descriptor);
}

// Fills a descriptor (copied from the template) to create model_id in front of the player.
// Returns 0, 4 (no player) or 5 (spot taken by recent spawns); writes the chosen spot to *target.
int prepare_descriptor(uint8_t* descriptor, uint32_t model_id, world_position* target) {
    uintptr_t entity = 0;
    uintptr_t controller = 0;
    world_position player{};
    std::array<float, 16> m{};
    if (!local_player_body(&entity, &controller) || !read_matrix_world(entity + entity_matrix_offset, &player) ||
        !host_api->read_memory(entity + entity_matrix_offset, m.data(), sizeof(m))) {
        return 4;
    }

    const float forward_length = std::sqrt(m[4] * m[4] + m[5] * m[5]);
    const float fx = forward_length > 0.01f ? m[4] / forward_length : 0.0f;
    const float fy = forward_length > 0.01f ? m[5] / forward_length : 1.0f;
    // Spot in front of the player, shifted sideways (to the right) while a recent spawn occupies it.
    float target_x = player.x + fx * spawn_distance;
    float target_y = player.y + fy * spawn_distance;
    const auto occupied = [&](float x, float y) {
        for (size_t i = 0; i < recent_spawn_count; ++i) {
            const float dx = recent_spawns[i].x - x;
            const float dy = recent_spawns[i].y - y;
            if (std::sqrt(dx * dx + dy * dy) < spawn_clearance) {
                return true;
            }
        }
        return false;
    };
    int shifts = 0;
    while (occupied(target_x, target_y)) {
        if (++shifts > 4) {
            return 5;
        }
        target_x += fy * spawn_clearance; // (fy, -fx) is the right-hand side of (fx, fy)
        target_y -= fx * spawn_clearance;
    }
    float matrix[15] = {
        m[0], m[1], m[2], 0.0f,   // right
        m[4], m[5], m[6], 0.0f,   // forward
        m[8], m[9], m[10], 0.0f,  // up
        target_x, target_y, player.z + 0.5f,
    };
    std::memcpy(descriptor + descriptor_model_offset, &model_id, sizeof(model_id));
    std::memcpy(descriptor + descriptor_matrix_offset, matrix, sizeof(matrix)); // keeps the request's 4th float
    // The descriptor comes from a genuine request for this same model, so its model-specific setup
    // (arrays at +0xCC, +0x144, +0x354 and extras at +0x7C, copied by 0x140F3EC60) stays coherent.
    *target = {target_x, target_y, player.z + 0.5f};
    return 0;
}

// Fault details from the last guarded spawn (code, faulting RVA, accessed address).
std::atomic<uint32_t> fault_code{0};
std::atomic<uintptr_t> fault_rva{0};
std::atomic<uintptr_t> fault_address{0};

int record_fault(EXCEPTION_POINTERS* info) {
    fault_code.store(info->ExceptionRecord->ExceptionCode);
    const auto at = reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress);
    fault_rva.store(at >= image_base && at < image_base + expected_image_size ? at - image_base : at);
    fault_address.store(info->ExceptionRecord->NumberParameters >= 2
            ? static_cast<uintptr_t>(info->ExceptionRecord->ExceptionInformation[1])
            : 0);
    return EXCEPTION_EXECUTE_HANDLER;
}

int guarded_spawn(void* descriptor, uintptr_t* vehicle) {
    __try {
        *vehicle = original_vehicle_create(descriptor);
        if (!*vehicle) {
            return 2;
        }
        void* manager = *reinterpret_cast<void**>(image_base + vehicle_manager_rva);
        if (manager) {
            title_function<vehicle_register_fn>(vehicle_register_rva)(manager, *vehicle, descriptor, -1);
        }
        return 1;
    } __except (record_fault(GetExceptionInformation())) {
        return 3;
    }
}

// Runs on the title's update thread (frame tick). Returns a spawn_result code.
int perform_spawn(uint32_t model_id) {
    if (!template_ready.load(std::memory_order_acquire)) {
        return 6;
    }
    uint8_t* descriptor = spawn_descriptors[next_descriptor++ % spawn_descriptors.size()].bytes;
    bool found = false;
    lock_template();
    for (size_t i = 0; i < model_template_count && !found; ++i) {
        if (model_templates[i].model_id == model_id) {
            std::memcpy(descriptor, model_templates[i].bytes, descriptor_size);
            found = true;
        }
    }
    unlock_template();
    if (!found) {
        return 7;
    }
    world_position target{};
    if (const int prepared = prepare_descriptor(descriptor, model_id, &target); prepared != 0) {
        return prepared;
    }
    uintptr_t vehicle = 0;
    inside_our_spawn = true;
    const int result = guarded_spawn(descriptor, &vehicle);
    inside_our_spawn = false;
    spawned_vehicle.store(vehicle, std::memory_order_release);
    if (result == 1) {
        recent_spawns[next_recent_spawn] = target;
        next_recent_spawn = (next_recent_spawn + 1) % recent_spawns.size();
        recent_spawn_count = (std::min)(recent_spawn_count + 1, recent_spawns.size());
        spawn_target = target;
        world_position placed{};
        spawned_at_valid.store(read_matrix_world(vehicle + entity_matrix_offset, &placed), std::memory_order_release);
        spawned_at = placed;
    }
    return result;
}

uint8_t __fastcall loadout_gate_detour(uintptr_t owner) {
    const uint8_t allowed = original_loadout_gate(owner);
    return allowed || giving_weapon ? 1 : 0;
}

uintptr_t __fastcall loadout_lookup_detour(uint32_t id) {
    if (id == weapon_loadout_id && giving_weapon) {
        return reinterpret_cast<uintptr_t>(&weapon_give.id);
    }
    return original_loadout_lookup(id);
}

bool guarded_give_loadout(uintptr_t entity) {
    __try {
        empty_callbacks callbacks{};
        uint32_t out = 0;
        giving_weapon = true;
        title_function<give_loadout_fn>(give_loadout_rva)(&out, entity, weapon_loadout_id, weapon_give_reason, 0, 0,
            callbacks.big, callbacks.first, callbacks.second);
        giving_weapon = false;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        giving_weapon = false;
        return false;
    }
}

// Title thread. Builds the one-entry loadout for the requested weapon and gives it to the player.
int perform_weapon_give(uint32_t index) {
    uintptr_t entity = 0;
    if (!host_api->read_memory(image_base + local_player_info_rva, &entity, sizeof(entity)) || !entity) {
        return 3;
    }
    std::memset(&weapon_give, 0, sizeof(weapon_give));
    *reinterpret_cast<uintptr_t*>(weapon_give.entry) = image_base + loadout_item_entry_vtable_rva;
    *reinterpret_cast<uint32_t*>(weapon_give.entry + 0x1C) = weapon_catalog[index].preset;
    // +0x24: ammunition given with the weapon (0x141669750 returns it unless flag 0x4 of +0x28 asks
    // for the weapon's default); the title's own NPC entries carry e.g. 72 for a pistol.
    *reinterpret_cast<uint32_t*>(weapon_give.entry + 0x24) = weapon_ammo;
    weapon_give.entries[0] = reinterpret_cast<uintptr_t>(weapon_give.entry);
    weapon_give.id = weapon_loadout_id;
    weapon_give.entry_list = reinterpret_cast<uintptr_t>(weapon_give.entries);
    weapon_give.entry_count = 1;
    return guarded_give_loadout(entity) ? 1 : 2;
}

// Instant spawns and gives: the request made from the menu runs on the very next frame, on the
// title thread.
void __fastcall frame_tick_detour() {
    original_frame_tick();
    if (spawn_pending.exchange(false, std::memory_order_acq_rel)) {
        spawn_result.store(perform_spawn(spawn_model_id.load(std::memory_order_acquire)), std::memory_order_release);
    }
    if (const uint32_t request = weapon_request.exchange(0, std::memory_order_acq_rel); request != 0) {
        weapon_result_index.store(request - 1, std::memory_order_relaxed);
        weapon_result.store(perform_weapon_give(request - 1), std::memory_order_release);
    }
}

bool bind_weapons() {
    for (const auto& signature : weapon_signatures) {
        std::array<uint8_t, 12> actual{};
        if (!host_api->read_memory(image_base + signature.rva, actual.data(), actual.size()) ||
            actual != signature.bytes) {
            log_line("Cheat Menu: weapon signature mismatch at RVA %08llX", static_cast<unsigned long long>(signature.rva));
            return false;
        }
    }
    if (!host_api->install_hook(reinterpret_cast<void*>(image_base + loadout_gate_rva),
            reinterpret_cast<void*>(&loadout_gate_detour), reinterpret_cast<void**>(&original_loadout_gate)) ||
        !host_api->install_hook(reinterpret_cast<void*>(image_base + loadout_lookup_rva),
            reinterpret_cast<void*>(&loadout_lookup_detour), reinterpret_cast<void**>(&original_loadout_lookup))) {
        log_line("Cheat Menu: weapon hooks could not be installed");
        return false;
    }
    if (!original_frame_tick &&
        !host_api->install_hook(reinterpret_cast<void*>(image_base + frame_tick_rva),
            reinterpret_cast<void*>(&frame_tick_detour), reinterpret_cast<void**>(&original_frame_tick))) {
        log_line("Cheat Menu: frame tick hook could not be installed");
        return false;
    }
    log_line("Cheat Menu: weapon give ready; the weapon list is read once in game");
    return true;
}

int guarded_text_find(uint32_t hash, uintptr_t* value) {
    __try {
        uint64_t context = 0; // invalid: the title substitutes its current one
        *value = title_function<text_find_fn>(text_find_rva)(&context, hash, nullptr);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 1;
    }
}

// The title's display text for a label hash, in the game's language. False when it has none.
bool game_text(uint32_t hash, char* out, size_t size) {
    uintptr_t value = 0;
    if (guarded_text_find(hash, &value) != 0 || !value) {
        return false;
    }
    uintptr_t vtable = 0;
    uintptr_t text = 0;
    if (!host_api->read_memory(value, &vtable, sizeof(vtable))) {
        return false;
    }
    if (vtable == image_base + text_value_vtable_rva) {
        host_api->read_memory(value + 0x08, &text, sizeof(text));
    } else if (vtable == image_base + text_forms_vtable_rva) {
        uintptr_t forms = 0;
        if (host_api->read_memory(value + 0x10, &forms, sizeof(forms)) && forms) {
            host_api->read_memory(forms, &text, sizeof(text));
        }
    }
    if (!text) {
        return false;
    }
    size_t length = 0;
    while (length + 1 < size) {
        char c = 0;
        if (!host_api->read_memory(text + length, &c, 1) || c == '\0') {
            break;
        }
        out[length++] = c;
    }
    out[length] = '\0';
    return length > 0;
}

int find_found_weapon(const std::array<catalog_weapon, 192>& list, size_t count, uint32_t type) {
    for (size_t i = 0; i < count; ++i) {
        if (list[i].type == type) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// How many weapon types a preset mentions (its own counts once). The plainest preset of a weapon,
// with no extra weapon attached, is the one given.
size_t preset_weapon_mentions(uintptr_t preset, const std::array<catalog_weapon, 192>& list, size_t count) {
    std::array<uint32_t, 0x20> head{};
    std::array<uint32_t, 0x40> sub{};
    if (!host_api->read_memory(preset, head.data(), sizeof(head))) {
        return SIZE_MAX;
    }
    uintptr_t sub_address = 0;
    std::memcpy(&sub_address, &head[4], sizeof(sub_address)); // +0x10
    if (sub_address) {
        host_api->read_memory(sub_address, sub.data(), sizeof(sub));
    }
    size_t mentions = 0;
    for (const uint32_t value : head) {
        mentions += find_found_weapon(list, count, value) >= 0 ? 1 : 0;
    }
    for (const uint32_t value : sub) {
        mentions += find_found_weapon(list, count, value) >= 0 ? 1 : 0;
    }
    return mentions;
}

bool build_weapon_catalog() {
    uintptr_t database = 0;
    uintptr_t entries = 0;
    uint16_t entry_count = 0;
    if (!host_api->read_memory(image_base + item_database_rva, &database, sizeof(database)) || !database ||
        !host_api->read_memory(database + 0x58, &entries, sizeof(entries)) || !entries ||
        !host_api->read_memory(database + 0x60, &entry_count, sizeof(entry_count)) || !entry_count) {
        return false; // not in game yet
    }
    // 1. Every item of the weapon kind, placeholders left out.
    static std::array<catalog_weapon, 192> found{};
    size_t found_count = 0;
    std::array<uint8_t, item_entry_size * 64> chunk{};
    for (size_t first = 0; first < entry_count; first += 64) {
        const size_t batch = (std::min)(static_cast<size_t>(64), entry_count - first);
        if (!host_api->read_memory(entries + first * item_entry_size, chunk.data(), batch * item_entry_size)) {
            return false;
        }
        for (size_t i = 0; i < batch && found_count < found.size(); ++i) {
            uint32_t type = 0;
            uint32_t kind = 0;
            std::memcpy(&type, &chunk[i * item_entry_size + 0x10], sizeof(type));
            std::memcpy(&kind, &chunk[i * item_entry_size + 0x18], sizeof(kind));
            if (kind == weapon_item_kind &&
                std::find(placeholder_weapon_types.begin(), placeholder_weapon_types.end(), type) ==
                    placeholder_weapon_types.end()) {
                found[found_count++] = {type, 0, {}};
            }
        }
    }
    // 2. The plainest preset of each weapon.
    uintptr_t table = 0;
    uintptr_t heap = 0;
    uint32_t preset_count = 0;
    uintptr_t offsets = 0;
    if (!host_api->read_memory(image_base + item_preset_table_rva, &table, sizeof(table)) || !table ||
        !host_api->read_memory(image_base + metadata_heap_rva, &heap, sizeof(heap)) || !heap ||
        !host_api->read_memory(table + 0x14, &preset_count, sizeof(preset_count)) ||
        !host_api->read_memory(table + 0x18, &offsets, sizeof(offsets)) || !offsets) {
        return false;
    }
    static std::array<size_t, 192> best{};
    best.fill(SIZE_MAX);
    for (uint32_t i = 0; i < preset_count; ++i) {
        uint32_t offset = 0;
        uintptr_t descriptor = 0;
        uint32_t type = 0;
        uint32_t hash = 0;
        if (!host_api->read_memory(offsets + 4ULL * i, &offset, sizeof(offset)) || !offset ||
            !host_api->read_memory(heap + offset + 0x28, &descriptor, sizeof(descriptor)) || !descriptor ||
            !host_api->read_memory(descriptor + 0x20, &type, sizeof(type)) ||
            !host_api->read_memory(heap + offset + 0x20, &hash, sizeof(hash))) {
            continue;
        }
        const int index = find_found_weapon(found, found_count, type);
        if (index < 0) {
            continue;
        }
        const size_t mentions = preset_weapon_mentions(heap + offset, found, found_count);
        if (mentions < best[static_cast<size_t>(index)]) {
            best[static_cast<size_t>(index)] = mentions;
            found[static_cast<size_t>(index)].preset = hash;
        }
    }
    // 3. Names in the game's language; weapons without a preset cannot be given.
    size_t count = 0;
    for (size_t i = 0; i < found_count; ++i) {
        if (!found[i].preset) {
            continue;
        }
        catalog_weapon& weapon = weapon_catalog[count++];
        weapon = found[i];
        if (!game_text(weapon.type, weapon.name, sizeof(weapon.name))) {
            std::snprintf(weapon.name, sizeof(weapon.name), "Weapon %08X", weapon.type);
        }
    }
    std::sort(weapon_catalog.begin(), weapon_catalog.begin() + static_cast<ptrdiff_t>(count),
        [](const catalog_weapon& a, const catalog_weapon& b) { return _stricmp(a.name, b.name) < 0; });
    weapon_count = count;
    selected_weapon = 0;
    log_line("Cheat Menu: %zu weapons read from the game (%zu of the weapon kind)", count, found_count);
    return count != 0;
}

void request_weapon() {
    if (!weapons_bound) {
        set_status(tone::bad, "Weapons locked: loadout code does not match build 6AF783D4");
        return;
    }
    if (!weapon_count) {
        set_status(tone::info, "The weapon list loads once you are in game");
        return;
    }
    weapon_result.store(0, std::memory_order_release);
    weapon_request.store(static_cast<uint32_t>(selected_weapon) + 1, std::memory_order_release);
    set_status(tone::info, "Giving %s...", weapon_catalog[selected_weapon].name);
}

// The player's equipment (weapon component, ped component slot 0x4B; lookup 0x144F3A1D0): at
// +0x1410, +0x78 entry pointers and +0x88 an 18-byte map slot -> entry index (0xFF empty); each
// entry's +0x28 is the item type. The title carries 2 weapons per category (handguns, long guns);
// a weapon given beyond that lands in the inventory without being equipped.
constexpr uintptr_t component_count_rva = 0x0ABBEECC;
constexpr uintptr_t component_index_rva = 0x0ABBEED8;
constexpr uintptr_t component_arrays_rva = 0x0ABBEEE8;
constexpr uint32_t weapon_component_slot = 0x4B;

// 1 equipped, 0 not equipped, -1 unknown.
int weapon_equipped(uint32_t type) {
    uintptr_t info = 0;
    uint32_t handle = 0;
    uint32_t per = 0;
    uintptr_t table = 0;
    uintptr_t arrays = 0;
    if (!host_api->read_memory(image_base + local_player_info_rva, &info, sizeof(info)) || !info ||
        !host_api->read_memory(info + player_ped_handle_offset, &handle, sizeof(handle)) ||
        !host_api->read_memory(image_base + component_count_rva, &per, sizeof(per)) ||
        !host_api->read_memory(image_base + component_index_rva, &table, sizeof(table)) ||
        !host_api->read_memory(image_base + component_arrays_rva, &arrays, sizeof(arrays))) {
        return -1;
    }
    uint16_t index = 0xFFFF;
    uintptr_t base = 0;
    uintptr_t stride = 0;
    if (!host_api->read_memory(table + 2ULL * ((handle & 0x1FFFF) * per + weapon_component_slot), &index, sizeof(index)) ||
        index == 0xFFFF ||
        !host_api->read_memory(arrays + 0x10ULL * weapon_component_slot, &base, sizeof(base)) ||
        !host_api->read_memory(arrays + 0x10ULL * weapon_component_slot + 8, &stride, sizeof(stride))) {
        return -1;
    }
    const uintptr_t equipment = base + index * stride + 0x1410;
    std::array<uint8_t, 18> slots{};
    uintptr_t entries = 0;
    if (!host_api->read_memory(equipment + 0x88, slots.data(), slots.size()) ||
        !host_api->read_memory(equipment + 0x78, &entries, sizeof(entries))) {
        return -1;
    }
    for (const uint8_t slot : slots) {
        uintptr_t entry = 0;
        uint32_t entry_type = 0;
        if (slot != 0xFF && host_api->read_memory(entries + 8ULL * slot, &entry, sizeof(entry)) && entry &&
            host_api->read_memory(entry + 0x28, &entry_type, sizeof(entry_type)) && entry_type == type) {
            return 1;
        }
    }
    return 0;
}

float weapon_check_timer = 0.0f; // > 0: waiting to see the last given weapon equipped
uint32_t weapon_check_index = 0;

void update_weapon_check(float delta) {
    if (weapon_check_timer <= 0.0f) {
        return;
    }
    if (!weapon_count) {
        weapon_check_timer = 0.0f;
        return;
    }
    const catalog_weapon& weapon = weapon_catalog[weapon_check_index % weapon_count];
    const int equipped = weapon_equipped(weapon.type);
    weapon_check_timer -= delta;
    if (equipped == 1) {
        weapon_check_timer = 0.0f;
        set_status(tone::good, "%s given and equipped, with ammunition", weapon.name);
    } else if (weapon_check_timer <= 0.0f) {
        set_status(equipped == 0 ? tone::bad : tone::info,
            equipped == 0 ? "%s is in your inventory but not equipped: 2 per category, drop one and give it again"
                          : "%s given", weapon.name);
    }
}

void report_weapon_result() {
    const int result = weapon_result.exchange(0, std::memory_order_acq_rel);
    if (result == 0) {
        return;
    }
    const uint32_t index = weapon_result_index.load(std::memory_order_relaxed) % weapon_count;
    const char* name = weapon_catalog[index].name;
    if (result == 1) {
        weapon_check_index = index;
        weapon_check_timer = 2.0f; // the title equips through a deferred transaction
        set_status(tone::info, "%s given, equipping...", name);
    } else if (result == 3) {
        set_status(tone::bad, "No local player yet");
    } else {
        weapons_bound = false;
        set_status(tone::bad, "Giving %s faulted; weapons disabled (see gta6-mod-sdk.log)", name);
    }
}

// The local player entity is the object the title keeps at local_player_info_rva (its +0x9C is the
// ped handle). Damage victims carry the same handle at +0x9C, so a handle match also counts in case
// the title ever passes another object for the same ped. Runs on whatever thread applies damage.
bool is_local_player(uintptr_t entity) {
    if (!entity) {
        return false;
    }
    const uintptr_t player = *reinterpret_cast<const uintptr_t*>(image_base + local_player_info_rva);
    if (!player) {
        return false;
    }
    if (entity == player) {
        return true;
    }
    const uint32_t player_handle = *reinterpret_cast<const uint32_t*>(player + player_ped_handle_offset);
    return player_handle != 0 && *reinterpret_cast<const uint32_t*>(entity + player_ped_handle_offset) == player_handle;
}

// Returns true when the damage must be dropped. Faults (a victim we cannot read) let it through.
bool god_mode_blocks(uintptr_t victim) {
    if (!god_mode.load(std::memory_order_relaxed)) {
        return false;
    }
    damage_seen.fetch_add(1, std::memory_order_relaxed);
    bool player = false;
    __try {
        player = is_local_player(victim);
        if (!player && victim) {
            last_other_victim.store(victim, std::memory_order_relaxed);
            last_other_handle.store(*reinterpret_cast<const uint32_t*>(victim + player_ped_handle_offset),
                std::memory_order_relaxed);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (player) {
        damage_blocked.fetch_add(1, std::memory_order_relaxed);
    }
    return player;
}

void __fastcall ped_damage_event_detour(uintptr_t event, uintptr_t victim, uintptr_t arg3, uintptr_t result,
    uintptr_t arg5, uintptr_t arg6, uintptr_t arg7, uintptr_t arg8, uintptr_t arg9) {
    if (god_mode_blocks(victim)) {
        return; // the whole event is dropped: no health change, no "killed" bit in result
    }
    original_ped_damage_event(event, victim, arg3, result, arg5, arg6, arg7, arg8, arg9);
}

// Only reached when the outer hook is missing (or let the event through for another ped).
void __fastcall ped_damage_detour(uintptr_t context, uintptr_t entity, float damage, uintptr_t result,
    uintptr_t arg5, uintptr_t arg6, uintptr_t arg7, uintptr_t arg8, uintptr_t arg9) {
    if (!god_event_hooked && god_mode_blocks(entity)) {
        return; // result is left as the caller filled it: no damage, no "killed" bit
    }
    original_ped_damage(context, entity, damage, result, arg5, arg6, arg7, arg8, arg9);
}

bool signature_matches(const code_signature& signature) {
    std::array<uint8_t, 12> actual{};
    return host_api->read_memory(image_base + signature.rva, actual.data(), actual.size()) &&
           actual == signature.bytes;
}

bool bind_god_mode() {
    if (signature_matches(ped_damage_event_signature) &&
        host_api->install_hook(reinterpret_cast<void*>(image_base + ped_damage_event_rva),
            reinterpret_cast<void*>(&ped_damage_event_detour), reinterpret_cast<void**>(&original_ped_damage_event))) {
        god_event_hooked = true;
        log_line("Cheat Menu: god mode event hook installed at RVA %08llX",
            static_cast<unsigned long long>(ped_damage_event_rva));
    } else {
        log_line("Cheat Menu: god mode event hook unavailable at RVA %08llX; using the damage hook only",
            static_cast<unsigned long long>(ped_damage_event_rva));
    }
    bool inner = false;
    if (signature_matches(ped_damage_signature) &&
        host_api->install_hook(reinterpret_cast<void*>(image_base + ped_damage_rva),
            reinterpret_cast<void*>(&ped_damage_detour), reinterpret_cast<void**>(&original_ped_damage))) {
        inner = true;
        log_line("Cheat Menu: god mode damage hook installed at RVA %08llX",
            static_cast<unsigned long long>(ped_damage_rva));
    } else {
        log_line("Cheat Menu: god mode damage hook unavailable at RVA %08llX",
            static_cast<unsigned long long>(ped_damage_rva));
    }
    return god_event_hooked || inner;
}

void toggle_god_mode() {
    if (!god_mode_bound) {
        set_status(tone::bad, "God mode locked: damage code does not match build 6AF783D4");
        return;
    }
    const bool enabled = !god_mode.load(std::memory_order_relaxed);
    god_mode.store(enabled, std::memory_order_relaxed);
    set_status(enabled ? tone::good : tone::info, "God mode %s (%u of %u hits blocked)", enabled ? "ON" : "OFF",
        damage_blocked.load(std::memory_order_relaxed), damage_seen.load(std::memory_order_relaxed));
    uintptr_t player = 0;
    host_api->read_memory(image_base + local_player_info_rva, &player, sizeof(player));
    uint32_t player_handle = 0;
    if (player) {
        host_api->read_memory(player + player_ped_handle_offset, &player_handle, sizeof(player_handle));
    }
    log_line("Cheat Menu: god mode %s; player %p handle %08X; last other victim %p handle %08X",
        enabled ? "on" : "off", reinterpret_cast<void*>(player), player_handle,
        reinterpret_cast<void*>(last_other_victim.load(std::memory_order_relaxed)),
        last_other_handle.load(std::memory_order_relaxed));
}

bool bind_vehicles() {
    for (const auto& signature : vehicle_signatures) {
        std::array<uint8_t, 12> actual{};
        if (!host_api->read_memory(image_base + signature.rva, actual.data(), actual.size()) ||
            actual != signature.bytes) {
            log_line("Cheat Menu: vehicle signature mismatch at RVA %08llX", static_cast<unsigned long long>(signature.rva));
            return false;
        }
    }
    if (!host_api->install_hook(reinterpret_cast<void*>(image_base + vehicle_create_rva),
            reinterpret_cast<void*>(&vehicle_create_detour), reinterpret_cast<void**>(&original_vehicle_create)) ||
        !host_api->install_hook(reinterpret_cast<void*>(image_base + frame_tick_rva),
            reinterpret_cast<void*>(&frame_tick_detour), reinterpret_cast<void**>(&original_frame_tick))) {
        log_line("Cheat Menu: vehicle hooks could not be installed");
        return false;
    }
    log_line("Cheat Menu: vehicle spawn hooks installed");
    return true;
}

// Model info for a registry model id (mirror of 0x144E929D0, reads only).
uintptr_t model_info_for(uint32_t model_id) {
    const uint32_t index = model_id & 0x3FFFFF;
    uintptr_t bitmap = 0;
    uintptr_t table = 0;
    uint32_t stride = 0;
    uint8_t bits = 0;
    uintptr_t info = 0;
    if (index == 0x3FFFFF || !host_api->read_memory(image_base + model_bitmap_rva, &bitmap, sizeof(bitmap)) ||
        !host_api->read_memory(image_base + model_table_rva, &table, sizeof(table)) ||
        !host_api->read_memory(image_base + model_stride_rva, &stride, sizeof(stride)) || !bitmap || !table ||
        !host_api->read_memory(bitmap + (index >> 3), &bits, sizeof(bits)) || !((bits >> (index & 7)) & 1) ||
        !host_api->read_memory(table + static_cast<uintptr_t>(index) * stride, &info, sizeof(info))) {
        return 0;
    }
    return info;
}

// Spawnable models: those the title recently created as parked cars (a genuine request is cached).
void refresh_loaded_models() {
    if (!vehicles_bound) {
        return;
    }
    const uint32_t previous_id = loaded_model_count ? loaded_models[selected_model].id : 0;
    std::array<uint32_t, 96> ids{};
    size_t id_count = 0;
    lock_template();
    for (size_t i = 0; i < model_template_count && id_count < ids.size(); ++i) {
        ids[id_count++] = model_templates[i].model_id;
    }
    unlock_template();
    size_t count = 0;
    const uintptr_t model_vtable = image_base + vehicle_model_info_vtable_rva;
    for (size_t i = 0; i < id_count && count < loaded_models.size(); ++i) {
        const uintptr_t info = model_info_for(ids[i]);
        uintptr_t info_vtable = 0;
        uint32_t type = 0;
        uint32_t name_hash = 0;
        if (!info || !host_api->read_memory(info, &info_vtable, sizeof(info_vtable)) || info_vtable != model_vtable ||
            !host_api->read_memory(info + model_info_type_offset, &type, sizeof(type)) ||
            !host_api->read_memory(info + model_info_name_hash_offset, &name_hash, sizeof(name_hash))) {
            continue;
        }
        loaded_models[count++] = {info, ids[i], type, vehicle_display_name(name_hash)};
    }
    // Named vehicles alphabetically first, then the unnamed ones by model id.
    std::sort(loaded_models.begin(), loaded_models.begin() + static_cast<ptrdiff_t>(count),
        [](const loaded_model& a, const loaded_model& b) {
            if ((a.name != nullptr) != (b.name != nullptr)) {
                return a.name != nullptr;
            }
            if (a.name && b.name) {
                return _stricmp(a.name, b.name) < 0;
            }
            return (a.id & 0x3FFFFF) < (b.id & 0x3FFFFF);
        });
    loaded_model_count = count;
    selected_model = 0;
    for (size_t i = 0; i < count; ++i) {
        if (loaded_models[i].id == previous_id) {
            selected_model = i;
        }
    }
}

void request_spawn() {
    if (!vehicles_bound) {
        set_status(tone::bad, spawn_faults >= 3 ? "Vehicle spawning disabled after repeated faults (F9 reloads the mod)"
                                                : "Vehicle spawning locked: spawn code does not match build 6AF783D4");
        return;
    }
    if (!loaded_model_count) {
        set_status(tone::bad, "No car model ready yet: the game has not placed parked cars since loading");
        return;
    }
    char histogram[200] = "";
    for (size_t type = 0, used = 0; type < request_type_counts.size(); ++type) {
        if (const uint32_t n = request_type_counts[type].load(std::memory_order_relaxed)) {
            used += static_cast<size_t>(std::snprintf(histogram + used, sizeof(histogram) - used, " %zu:%u", type, n));
            if (used >= sizeof(histogram) - 16) {
                break;
            }
        }
    }
    log_line("Cheat Menu: creation requests seen by type:%s", histogram);
    spawn_model_id.store(loaded_models[selected_model].id, std::memory_order_release);
    spawn_result.store(0, std::memory_order_release);
    spawn_pending.store(true, std::memory_order_release);
    if (loaded_models[selected_model].name) {
        set_status(tone::info, "Spawning %s...", loaded_models[selected_model].name);
    } else {
        set_status(tone::info, "Spawning model %u...", loaded_models[selected_model].id & 0x3FFFFF);
    }
}

void report_spawn_result() {
    const int result = spawn_result.exchange(0, std::memory_order_acq_rel);
    switch (result) {
    case 1:
        spawn_faults = 0;
        log_line("Cheat Menu: spawned vehicle %p (model id %08X)", reinterpret_cast<void*>(spawned_vehicle.load()),
            spawn_model_id.load());
        if (spawned_at_valid.load(std::memory_order_acquire)) {
            log_line("Cheat Menu: placed at (%.1f, %.1f, %.1f), target (%.1f, %.1f, %.1f)", spawned_at.x,
                spawned_at.y, spawned_at.z, spawn_target.x, spawn_target.y, spawn_target.z);
        } else {
            log_line("Cheat Menu: spawned vehicle has no readable matrix yet");
        }
        set_status(tone::good, "Vehicle spawned in front of you");
        break;
    case 5:
        set_status(tone::bad, "Your last vehicles block the spot; move a few metres and try again");
        break;
    case 6:
        set_status(tone::bad, "Not ready yet: the game has not placed a parked car since loading; try again shortly");
        break;
    case 7:
        set_status(tone::bad, "No spawn data for this model any more; pick another one");
        break;
    case 2:
        spawn_faults = 0;
        log_line("Cheat Menu: the title refused to create model id %08X", spawn_model_id.load());
        set_status(tone::bad, "The game refused this vehicle; try another model");
        break;
    case 3:
        // A fault is caught by the guard; only give up after several in a row.
        log_line("Cheat Menu: vehicle spawn faulted (model id %08X): exception %08X at RVA %llX, address %llX",
            spawn_model_id.load(), fault_code.load(), static_cast<unsigned long long>(fault_rva.load()),
            static_cast<unsigned long long>(fault_address.load()));
        if (++spawn_faults >= 3) {
            vehicles_bound = false;
            set_status(tone::bad, "Vehicle spawning disabled after 3 faults in a row (see gta6-mod-sdk.log)");
        } else {
            set_status(tone::bad, "Vehicle spawn faulted (%d/3); try again or pick another model", spawn_faults);
        }
        break;
    case 4:
        set_status(tone::bad, "Spawn: no local player yet");
        break;
    default:
        break;
    }
}

// Title thread. The present value a setter is about to replace: the clip (total = false) or the
// total of the record the setter would pick. False when the weapon has no such count.
bool weapon_count_now(uintptr_t weapon, int32_t record, bool total, int32_t* out) {
    const bool records = (*reinterpret_cast<const uint8_t*>(weapon + weapon_flags_offset) & 2) != 0;
    if (!records) {
        if (!total) {
            return false; // the clip setter does nothing for these
        }
        *out = *reinterpret_cast<const int16_t*>(weapon + weapon_plain_total_offset);
        return true;
    }
    const uint32_t count = *reinterpret_cast<const uint16_t*>(weapon + weapon_record_count_offset);
    int32_t index = record;
    if (record < 0 || static_cast<uint32_t>(record) >= count) {
        index = *reinterpret_cast<const int32_t*>(weapon + weapon_current_record_offset);
    }
    const uintptr_t list = *reinterpret_cast<const uintptr_t*>(weapon + weapon_records_offset);
    if (index < 0 || static_cast<uint32_t>(index) >= count || !list) {
        return false;
    }
    const uintptr_t entry = list + static_cast<size_t>(index) * weapon_record_size;
    *out = *reinterpret_cast<const int32_t*>(entry + (total ? record_total_offset : record_clip_offset));
    return true;
}

// Title thread, inside the caller's __try. The setters report every change to the weapon's ammo
// store at +0x348 (vtable 0x06396DB0). The store is a part, at +0x10, of an object whose +0x08 is
// the holder: the same ped object the wallet walks (the store's own handlers read it as
// [store - 8]). Weapons nobody's inventory backs have no store. The weapon's +0x340 is no help: it
// is the weapon's own world object, not the ped holding it.
bool weapon_is_players(uintptr_t weapon) {
    const uintptr_t player = *reinterpret_cast<const uintptr_t*>(image_base + local_player_info_rva);
    const uintptr_t store = *reinterpret_cast<const uintptr_t*>(weapon + weapon_store_offset);
    if (!player || !store || *reinterpret_cast<const uintptr_t*>(store) != image_base + ammo_store_vtable_rva) {
        return false;
    }
    const uintptr_t holder = *reinterpret_cast<const uintptr_t*>(store - 8);
    return holder && (holder == cached_player_ped.load(std::memory_order_relaxed) || holder == player);
}

// Menu thread: keeps the player's ped for the check above.
void update_ammo(float delta) {
    if (!unlimited_ammo.load(std::memory_order_relaxed) && !jam_guns.load(std::memory_order_relaxed)) {
        return;
    }
    ammo_ped_timer -= delta;
    if (ammo_ped_timer <= 0.0f) {
        ammo_ped_timer = 1.0f;
        cached_player_ped.store(local_player_ped(), std::memory_order_relaxed);
    }
}

// The value to hand to the title's setter: the present one when ours is on, the weapon is the
// local player's and the write would lower the count. Faults let the title's value through.
int32_t held_ammo(uintptr_t weapon, int32_t value, int32_t record, bool total) {
    const bool unlimited = unlimited_ammo.load(std::memory_order_relaxed);
    const bool jam = jam_guns.load(std::memory_order_relaxed);
    if ((!unlimited && !jam) || !weapon) {
        return value;
    }
    ammo_seen.fetch_add(1, std::memory_order_relaxed);
    __try {
        if (!weapon_is_players(weapon)) {
            // Only once the player's ped is known, so the player's own weapon is never taken for
            // somebody else's.
            if (jam && value > 0 && cached_player_ped.load(std::memory_order_relaxed)
                && *reinterpret_cast<const uintptr_t*>(image_base + local_player_info_rva)) {
                ammo_jammed.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            return value;
        }
        if (!unlimited) {
            return value;
        }
        int32_t now = 0;
        if (weapon_count_now(weapon, record, total, &now) && value < now) {
            ammo_held.fetch_add(1, std::memory_order_relaxed);
            return now;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return value;
}

uintptr_t __fastcall weapon_set_clip_detour(uintptr_t weapon, int32_t value, int32_t record) {
    return original_weapon_set_clip(weapon, held_ammo(weapon, value, record, false), record);
}

uintptr_t __fastcall weapon_set_total_detour(uintptr_t weapon, int32_t value, int32_t record) {
    return original_weapon_set_total(weapon, held_ammo(weapon, value, record, true), record);
}

bool signature_matches(const code_signature& signature);

bool bind_ammo() {
    if (!signature_matches(weapon_set_clip_signature) || !signature_matches(weapon_set_total_signature)) {
        log_line("Cheat Menu: ammo setters do not match at RVA %08llX / %08llX",
            static_cast<unsigned long long>(weapon_set_clip_rva), static_cast<unsigned long long>(weapon_set_total_rva));
        return false;
    }
    const bool clip = host_api->install_hook(reinterpret_cast<void*>(image_base + weapon_set_clip_rva),
        reinterpret_cast<void*>(&weapon_set_clip_detour), reinterpret_cast<void**>(&original_weapon_set_clip)) != 0;
    const bool total = clip && host_api->install_hook(reinterpret_cast<void*>(image_base + weapon_set_total_rva),
        reinterpret_cast<void*>(&weapon_set_total_detour), reinterpret_cast<void**>(&original_weapon_set_total)) != 0;
    log_line("Cheat Menu: unlimited ammo hooks: clip %s, total %s", clip ? "installed" : "FAILED",
        total ? "installed" : "FAILED");
    return clip && total;
}

bool crime_state_is_players(uintptr_t state) {
    const uintptr_t player = *reinterpret_cast<const uintptr_t*>(image_base + local_player_info_rva);
    const uintptr_t entity = *reinterpret_cast<const uintptr_t*>(state + crime_entity_offset) & ~uintptr_t{0xF};
    return player && entity == player;
}

bool crime_state_dirty(uintptr_t state) {
    const int32_t score = *reinterpret_cast<const int32_t*>(state + crime_score_offset);
    const int32_t level = *reinterpret_cast<const int32_t*>(state + crime_level_offset);
    const uint32_t incident = *reinterpret_cast<const uint32_t*>(state + crime_incident_offset);
    const uint32_t pending = *reinterpret_cast<const uint32_t*>(state + crime_incident_pending_offset);
    return score > 0 || level > 0 || (incident & 0x1FFFF) != 0x1FFFF || (pending & 0x1FFFF) != 0x1FFFF;
}

// ---- Hide Face and Clothes from Cops (frozen; change Never wanted below instead) ----

// Every frame, for the player's crime state: as soon as a score, a level or a police incident shows
// up, the title's own full reset of the state runs. Not more than about four times a second.
// The gun is not covered. After an officer radios it in, the HUD shows the gun icon, and neither
// emptying the state's description lists (+0x1460, +0x15E0, +0x1760, with 0x03013E80) nor clearing
// the low four bits of a chase's +0xACA8 removed it, though both found things to clear. Whatever
// drives that icon is somewhere else; it may be a live "visibly armed" check, not a stored record.
void hide_identity_frame(uintptr_t state) {
    if (hide_reset_wait > 0) {
        --hide_reset_wait;
    } else if (crime_state_dirty(state)) {
        hide_reset_wait = 15;
        title_function<crime_reset_fn>(crime_reset_rva)(state);
        hide_cleared.fetch_add(1, std::memory_order_relaxed);
    }
}

// Whenever a crime has changed the player's score: it is emptied before the title turns it into a
// level, so the level never leaves 0 and no "now wanted" change is announced.
void hide_identity_score(uintptr_t state) {
    int32_t* score = reinterpret_cast<int32_t*>(state + crime_score_offset);
    if (*score > 0) {
        *score = 0;
        hide_blocked.fetch_add(1, std::memory_order_relaxed);
    }
}

// ---- Never wanted (a copy of the above to improve on) ----

crime_commit_fn original_crime_commit = nullptr;
crime_deliver_fn original_crime_deliver = nullptr;
std::atomic<uint32_t> wanted_events_dropped{0};
std::atomic<uint32_t> wanted_events_passed{0}; // with the cheat off

bool crime_state_is_players(uintptr_t state);

bool crime_state_is_players_safe(uintptr_t state) {
    __try {
        return state && crime_state_is_players(state);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void __fastcall crime_deliver_detour(uintptr_t state, uintptr_t event, uintptr_t witness) {
    if (crime_state_is_players_safe(state)) {
        if (never_wanted.load(std::memory_order_relaxed)) {
            wanted_events_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        wanted_events_passed.fetch_add(1, std::memory_order_relaxed);
    }
    original_crime_deliver(state, event, witness);
}
std::atomic<uint32_t> wanted_crimes_dropped{0};
// With the cheat off: the player's crimes that went through untouched, so the row can show whether
// the title is creating and filing crimes at all.
std::atomic<uint32_t> wanted_crimes_passed{0};
std::atomic<uint32_t> wanted_crimes_unknown{0}; // crimes that name no culprit, let through

// The crime object names its own culprit: the title's first step in 0x030170D0 is the virtual call
// at +0x2F0 of the crime, which returns that entity (and the routine leaves when it is null). The
// second argument is somebody else, a witness when the caller already has one.
bool crime_is_players(uintptr_t crime) {
    __try {
        const uintptr_t player = *reinterpret_cast<const uintptr_t*>(image_base + local_player_info_rva);
        if (!player || !crime) {
            return false;
        }
        const uintptr_t table = *reinterpret_cast<const uintptr_t*>(crime);
        using culprit_fn = uintptr_t (*)(uintptr_t crime);
        const culprit_fn culprit_of = *reinterpret_cast<const culprit_fn*>(table + 0x2F0);
        const uintptr_t culprit = culprit_of(crime);
        if (!culprit) {
            wanted_crimes_unknown.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return culprit == player;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t __fastcall crime_commit_detour(uintptr_t crime, uintptr_t witness, uint32_t a3, uint32_t a4,
    uintptr_t a5, uintptr_t a6, uint8_t a7) {
    if (crime_is_players(crime)) {
        if (never_wanted.load(std::memory_order_relaxed)) {
            wanted_crimes_dropped.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        wanted_crimes_passed.fetch_add(1, std::memory_order_relaxed);
    }
    return original_crime_commit(crime, witness, a3, a4, a5, a6, a7);
}

// Menu thread.
void log_chase_notes() {
    const uint32_t serial = chase_note_serial.load(std::memory_order_acquire);
    if (serial == chase_note_logged) {
        return;
    }
    chase_note_logged = serial;
    if (serial > 40 && serial % 40 != 0) {
        return; // a chase the title refuses to end is retried four times a second
    }
    log_line("Cheat Menu: chase end try %u: stage %u -> %u, flags %016llX -> %016llX; %u ended, %u refused, %u found by sweep", serial,
        chase_note_stage_before.load(std::memory_order_relaxed), chase_note_stage_after.load(std::memory_order_relaxed),
        static_cast<unsigned long long>(chase_note_flags_before.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(chase_note_flags_after.load(std::memory_order_relaxed)),
        chases_ended.load(std::memory_order_relaxed), chase_end_refused.load(std::memory_order_relaxed),
        chase_sweep_found.load(std::memory_order_relaxed));
}

// Returns true when the state may be reset: no chase attached, the chase was ended, or the title
// kept refusing for about five seconds.
bool never_wanted_end_chase(uintptr_t state) {
    if (!chase_end_bound) {
        return true;
    }
    const uint32_t reference = *reinterpret_cast<const uint32_t*>(state + crime_incident_offset);
    if ((reference & 0x1FFFF) == 0x1FFFF) {
        chase_end_tries = 0;
        return true;
    }
    const uintptr_t incident = title_function<incident_from_ref_fn>(incident_from_ref_rva)(reference, 0);
    if (!incident) {
        chase_end_tries = 0;
        return true; // already over
    }
    const uint64_t ended_bit = 1ull << 33;
    const uint32_t stage_before = *reinterpret_cast<const uint32_t*>(incident + incident_stage_offset);
    const uint64_t flags_before = *reinterpret_cast<const uint64_t*>(incident + incident_flags_offset);
    title_function<incident_end_fn>(incident_end_rva)(incident);
    const uint32_t stage_after = *reinterpret_cast<const uint32_t*>(incident + incident_stage_offset);
    const uint64_t flags_after = *reinterpret_cast<const uint64_t*>(incident + incident_flags_offset);
    chase_note_stage_before.store(stage_before, std::memory_order_relaxed);
    chase_note_stage_after.store(stage_after, std::memory_order_relaxed);
    chase_note_flags_before.store(flags_before, std::memory_order_relaxed);
    chase_note_flags_after.store(flags_after, std::memory_order_relaxed);
    chase_note_serial.fetch_add(1, std::memory_order_release);
    if ((flags_after & ended_bit) != 0 && (flags_before & ended_bit) == 0) {
        chases_ended.fetch_add(1, std::memory_order_relaxed);
        chase_end_tries = 0;
        return true;
    }
    chase_end_refused.fetch_add(1, std::memory_order_relaxed);
    if (++chase_end_tries >= 20) {
        chase_end_tries = 0;
        return true;
    }
    return false;
}

// Ends one incident with the title's own routine; true when it took.
bool end_incident(uintptr_t incident) {
    const uint64_t ended_bit = 1ull << 33;
    const uint32_t stage_before = *reinterpret_cast<const uint32_t*>(incident + incident_stage_offset);
    const uint64_t flags_before = *reinterpret_cast<const uint64_t*>(incident + incident_flags_offset);
    if ((flags_before & ended_bit) != 0) {
        return true;
    }
    title_function<incident_end_fn>(incident_end_rva)(incident);
    const uint64_t flags_after = *reinterpret_cast<const uint64_t*>(incident + incident_flags_offset);
    chase_note_stage_before.store(stage_before, std::memory_order_relaxed);
    chase_note_stage_after.store(*reinterpret_cast<const uint32_t*>(incident + incident_stage_offset),
        std::memory_order_relaxed);
    chase_note_flags_before.store(flags_before, std::memory_order_relaxed);
    chase_note_flags_after.store(flags_after, std::memory_order_relaxed);
    chase_note_serial.fetch_add(1, std::memory_order_release);
    if ((flags_after & ended_bit) != 0) {
        chases_ended.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    chase_end_refused.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// About four times a second: every live incident whose suspect is the player is ended.
void never_wanted_sweep() {
    if (!chase_sweep_bound) {
        return;
    }
    if (chase_sweep_wait > 0) {
        --chase_sweep_wait;
        return;
    }
    chase_sweep_wait = 15;
    const uintptr_t player = *reinterpret_cast<const uintptr_t*>(image_base + local_player_info_rva);
    const uintptr_t pool = *reinterpret_cast<const uintptr_t*>(image_base + incident_pool_rva);
    if (!player || !pool) {
        return;
    }
    const uintptr_t items_at = *reinterpret_cast<const uintptr_t*>(pool);
    const uint32_t size = *reinterpret_cast<const uint32_t*>(pool + 0x08);
    const uint32_t capacity = *reinterpret_cast<const uint32_t*>(pool + 0x0C);
    const uint32_t* slots = *reinterpret_cast<const uint32_t* const*>(pool + 0x28);
    const uint32_t live = *reinterpret_cast<const uint32_t*>(pool + 0x30);
    if (!items_at || !slots || size < 0xB280 || capacity == 0 || capacity > 512) {
        return;
    }
    for (uint32_t i = 0; i < capacity; ++i) {
        if ((slots[i] & live) != live) {
            continue;
        }
        const uintptr_t incident = items_at + static_cast<uintptr_t>(i) * size;
        const uint32_t suspect = *reinterpret_cast<const uint32_t*>(incident + incident_suspect_offset);
        if ((suspect & 0x1FFFF) == 0x1FFFF) {
            continue;
        }
        if (title_function<suspect_entity_fn>(suspect_entity_rva)(suspect) != player) {
            continue;
        }
        if ((*reinterpret_cast<const uint64_t*>(incident + incident_flags_offset) & (1ull << 33)) == 0) {
            chase_sweep_found.fetch_add(1, std::memory_order_relaxed);
            end_incident(incident);
        }
    }
}

bool crime_state_is_players(uintptr_t state);

bool pursuit_state_is_players(uintptr_t state) {
    __try {
        return state && crime_state_is_players(state);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Title thread, when an officer notices somebody.
void __fastcall pursuit_raise_detour(uintptr_t state, int32_t raised_to, uintptr_t officer, uint8_t notify) {
    if (never_wanted.load(std::memory_order_relaxed) && pursuit_state_is_players(state)) {
        sightings_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    original_pursuit_raise(state, raised_to, officer, notify);
}

void never_wanted_frame(uintptr_t state) {
    never_wanted_sweep();
    // A status raised before the cheat was switched on.
    if (pursuit_bound && *reinterpret_cast<const int32_t*>(state + pursuit_status_offset) > 0) {
        title_function<pursuit_clear_fn>(pursuit_clear_rva)(state, 1);
        sightings_cleared.fetch_add(1, std::memory_order_relaxed);
    }
    // A heat zone that already exists is not touched: the area keeps the description the police
    // hold, and neither answering "not known here" for 0x00C28FD0 (whether an entity stands in a
    // zone that knows it) nor the reset below removed its red star. It goes by the title's rules.
    if (wanted_reset_wait > 0) {
        --wanted_reset_wait;
    } else if (crime_state_dirty(state)) {
        wanted_reset_wait = 15;
        if (!never_wanted_end_chase(state)) {
            return; // keep the reference so the next try can find the chase again
        }
        title_function<crime_reset_fn>(crime_reset_rva)(state);
        wanted_cleared.fetch_add(1, std::memory_order_relaxed);
    }
}

void never_wanted_score(uintptr_t state) {
    int32_t* score = reinterpret_cast<int32_t*>(state + crime_score_offset);
    if (*score > 0) {
        *score = 0;
        wanted_blocked.fetch_add(1, std::memory_order_relaxed);
    }
}

// Title thread, inside the caller's __try. Raises only: the score the title asks for the level,
// written with the title's own steps. Lowering is left to the game and to Never wanted; taking
// the score away under a running chase left the stars in a state of their own.
void apply_wanted_level(uintptr_t state, int level) {
    const int32_t score = title_function<crime_threshold_fn>(crime_threshold_rva)(level);
    wanted_level_score.store(score, std::memory_order_relaxed);
    if (score <= 0) {
        wanted_level_outcome.store(2, std::memory_order_relaxed);
        return;
    }
    if (score <= *reinterpret_cast<const int32_t*>(state + crime_score_offset)) {
        wanted_level_outcome.store(3, std::memory_order_relaxed);
        return;
    }
    const uintptr_t entity = *reinterpret_cast<const uintptr_t*>(state + 8) & ~static_cast<uintptr_t>(0xF);
    const int32_t delta = score - *reinterpret_cast<const int32_t*>(state + crime_score_offset);
    const auto forced_record = title_function<crime_forced_record_fn>(crime_forced_record_rva);
    uintptr_t record = forced_record(state);
    if (delta > 0 && !record && entity) {
        // The crime the title files for this: against the ped, at the ped's place, with no victim
        // and no witness.
        alignas(16) uint8_t event[0x200] = {};
        alignas(16) uint8_t place_in[16];
        alignas(16) uint8_t place_out[16] = {};
        title_function<crime_event_construct_fn>(crime_event_construct_rva)(event);
        title_function<crime_event_fill_fn>(crime_event_fill_rva)(event, forced_crime_kind, entity, 0, 0, 0);
        std::memcpy(place_in, reinterpret_cast<const void*>(entity + entity_place_offset), sizeof(place_in));
        title_function<crime_event_place_fn>(crime_event_place_rva)(place_in, place_out);
        std::memcpy(event + crime_event_place_offset, place_out, sizeof(place_out));
        uint64_t* flags = reinterpret_cast<uint64_t*>(event + crime_event_flags_offset);
        *flags = (*flags & ~0x4000040ull) | 0x4000000ull;
        title_function<crime_event_send_fn>(crime_event_send_rva)(event, 0);
        record = forced_record(state);
        wanted_level_filed.store(record ? 1 : 2, std::memory_order_relaxed);
    }
    if (delta > 0 && record) {
        *reinterpret_cast<uint16_t*>(record + crime_record_score_offset) += static_cast<uint16_t>(delta);
        *reinterpret_cast<uint8_t*>(record + crime_event_flags_offset) |= 4;
    }
    title_function<crime_set_score_fn>(crime_set_score_rva)(state, score);
    const uint32_t* slot = title_function<crime_chase_slot_fn>(crime_chase_slot_rva)(state, crime_chase_slot_main);
    const uintptr_t chase = slot ? title_function<chase_from_ref_fn>(chase_from_ref_rva)(*slot, 0) : 0;
    if (chase && chase_sweep_bound
        && title_function<suspect_entity_fn>(suspect_entity_rva)(
            *reinterpret_cast<const uint32_t*>(chase + incident_suspect_offset)) == entity) {
        if (delta > 0 && record) {
            *reinterpret_cast<uint8_t*>(record + crime_event_flags_offset) |= 2;
        }
        title_function<chase_set_score_fn>(chase_set_score_rva)(chase,
            *reinterpret_cast<const int32_t*>(chase + chase_score_offset) + delta);
        wanted_level_chase.store(1, std::memory_order_relaxed);
    } else {
        wanted_level_chase.store(0, std::memory_order_relaxed);
    }
    original_crime_set_level(state, 0);
    wanted_level_outcome.store(1, std::memory_order_relaxed);
}

// Title thread, every frame for every crime state.
void __fastcall crime_publish_detour(uintptr_t block, uintptr_t state) {
    const bool hide = hide_identity.load(std::memory_order_relaxed);
    const bool never = never_wanted.load(std::memory_order_relaxed);
    const bool asked = wanted_level_request.load(std::memory_order_relaxed) >= 0;
    if ((hide || never || asked) && state) {
        __try {
            if (crime_state_is_players(state)) {
                if (asked) {
                    const int level = wanted_level_request.exchange(-1, std::memory_order_relaxed);
                    if (level >= 0) {
                        apply_wanted_level(state, level);
                    }
                }
                if (hide) {
                    hide_identity_frame(state);
                }
                if (never) {
                    never_wanted_frame(state);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    original_crime_publish(block, state);
}

// Title thread, whenever a crime has changed someone's score.
void __fastcall crime_set_level_detour(uintptr_t state, uint32_t stamp) {
    const bool hide = hide_identity.load(std::memory_order_relaxed);
    const bool never = never_wanted.load(std::memory_order_relaxed);
    if ((hide || never) && state) {
        __try {
            if (crime_state_is_players(state)) {
                if (hide) {
                    hide_identity_score(state);
                }
                if (never) {
                    never_wanted_score(state);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    original_crime_set_level(state, stamp);
}

bool bind_wanted() {
    if (!signature_matches(crime_state_signature) || !signature_matches(crime_publish_signature)
        || !signature_matches(crime_set_level_signature) || !signature_matches(crime_reset_signature)) {
        log_line("Cheat Menu: never wanted locked (crime code does not match)");
        return false;
    }
    const bool hooked = host_api->install_hook(reinterpret_cast<void*>(image_base + crime_publish_rva),
        reinterpret_cast<void*>(&crime_publish_detour), reinterpret_cast<void**>(&original_crime_publish)) != 0;
    const bool level = hooked && host_api->install_hook(reinterpret_cast<void*>(image_base + crime_set_level_rva),
        reinterpret_cast<void*>(&crime_set_level_detour), reinterpret_cast<void**>(&original_crime_set_level)) != 0;
    log_line("Cheat Menu: never wanted hooks: publish %s, set level %s", hooked ? "installed" : "FAILED",
        level ? "installed" : "FAILED");
    chase_end_bound = signature_matches(incident_from_ref_signature) && signature_matches(incident_end_signature);
    log_line("Cheat Menu: chase end %s", chase_end_bound ? "ready" : "locked (incident code does not match)");
    if (signature_matches(pursuit_raise_signature) && signature_matches(pursuit_clear_signature)) {
        pursuit_bound = host_api->install_hook(reinterpret_cast<void*>(image_base + pursuit_raise_rva),
            reinterpret_cast<void*>(&pursuit_raise_detour), reinterpret_cast<void**>(&original_pursuit_raise)) != 0;
    }
    log_line("Cheat Menu: pursuit status hook %s", pursuit_bound ? "installed" : "NOT installed");
    chase_sweep_bound = chase_end_bound && signature_matches(suspect_entity_signature);
    log_line("Cheat Menu: chase sweep %s", chase_sweep_bound ? "ready" : "locked");
    if (hooked && level && signature_matches(crime_commit_signature)) {
        const bool commit = host_api->install_hook(reinterpret_cast<void*>(image_base + crime_commit_rva),
            reinterpret_cast<void*>(&crime_commit_detour), reinterpret_cast<void**>(&original_crime_commit)) != 0;
        log_line("Cheat Menu: crime commit hook %s", commit ? "installed" : "FAILED");
        if (signature_matches(crime_deliver_signature)) {
            const bool deliver = host_api->install_hook(reinterpret_cast<void*>(image_base + crime_deliver_rva),
                reinterpret_cast<void*>(&crime_deliver_detour), reinterpret_cast<void**>(&original_crime_deliver)) != 0;
            log_line("Cheat Menu: crime deliver hook %s", deliver ? "installed" : "FAILED");
        } else {
            log_line("Cheat Menu: crime deliver code does not match");
        }
    }
    uint32_t raise_hash = 0x811C9DC5;
    __try {
        const uint8_t* code = reinterpret_cast<const uint8_t*>(image_base + crime_raise_rva);
        for (size_t i = 0; i < crime_raise_size; ++i) {
            raise_hash = (raise_hash ^ code[i]) * 0x01000193;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        raise_hash = 0;
    }
    wanted_level_bound = hooked && level && signature_matches(crime_threshold_signature)
        && raise_hash == crime_raise_hash;
    log_line("Cheat Menu: set wanted level %s", wanted_level_bound ? "ready" : "locked");
    return hooked && level;
}

// Menu thread, every frame: reads the player's wanted score and level for the row.
void update_wanted() {
    wanted_level_now = -1;
    wanted_police_engaged = false;
    if (!wanted_bound) {
        return;
    }
    __try {
        const uintptr_t player = *reinterpret_cast<const uintptr_t*>(image_base + local_player_info_rva);
        if (!player) {
            return;
        }
        const uint32_t handle = *reinterpret_cast<const uint32_t*>(player + player_ped_handle_offset);
        const uintptr_t state = title_function<crime_state_fn>(crime_state_rva)(handle);
        if (!state) {
            return;
        }
        wanted_level_now = *reinterpret_cast<const int32_t*>(state + crime_level_offset);
        wanted_score_now = *reinterpret_cast<const int32_t*>(state + crime_score_offset);
        const uint32_t chase = *reinterpret_cast<const uint32_t*>(state + crime_incident_offset);
        const int32_t sighting = *reinterpret_cast<const int32_t*>(state + pursuit_status_offset);
        const bool known_here = (*reinterpret_cast<const uint8_t*>(state + 0xCC8D) & 0x08) != 0;
        wanted_police_engaged = wanted_level_now > 0 || wanted_score_now > 0 || (chase & 0x1FFFF) != 0x1FFFF
            || sighting > 0 || known_here;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        wanted_level_now = -1;
        wanted_police_engaged = false;
    }
}

// Kept apart from the __try above: writes the level to the log whenever it changes.
void log_wanted_changes() {
    if (wanted_level_now != wanted_last_logged) {
        log_line("Cheat Menu: wanted level %d (was %d), score %d, never wanted %s, cleared %u, blocked %u",
            wanted_level_now, wanted_last_logged, wanted_score_now,
            never_wanted.load(std::memory_order_relaxed) ? "on" : "off",
            wanted_cleared.load(std::memory_order_relaxed), wanted_blocked.load(std::memory_order_relaxed));
        wanted_last_logged = wanted_level_now;
    }
}

// Applies a setting of the Wanted row. Hide Clothes and Face only keeps the police from learning who
// the player is; it cannot make them forget. So while they are after the player, or know them here,
// it is refused and the step goes on to the next setting in the direction asked for: Never wanted
// (which ends the chase, and leaves the title's heat zone behind) or back to Normal.
void set_wanted_setting(wanted_setting wanted, int direction) {
    if (!wanted_bound) {
        set_status(tone::bad, "Wanted locked: crime code does not match build 6AF783D4");
        return;
    }
    bool skipped = false;
    if (wanted == wanted_setting::unidentified && wanted_police_engaged) {
        skipped = true;
        wanted = direction < 0 ? wanted_setting::normal : wanted_setting::never;
    }
    if (wanted == wanted_now) {
        if (skipped) {
            set_status(tone::bad, "Hide Clothes and Face is not available: the police are already after you or know you here");
        }
        return;
    }
    if (wanted_now == wanted_setting::never) {
        log_line("Cheat Menu: never wanted off; %u crimes and %u delivered events dropped, %u with no culprit let through, %u resets",
            wanted_crimes_dropped.load(std::memory_order_relaxed), wanted_events_dropped.load(std::memory_order_relaxed),
            wanted_crimes_unknown.load(std::memory_order_relaxed), wanted_cleared.load(std::memory_order_relaxed));
    }
    hide_cleared.store(0, std::memory_order_relaxed);
    hide_blocked.store(0, std::memory_order_relaxed);
    wanted_crimes_dropped.store(0, std::memory_order_relaxed);
    wanted_events_dropped.store(0, std::memory_order_relaxed);
    sightings_dropped.store(0, std::memory_order_relaxed);
    sightings_cleared.store(0, std::memory_order_relaxed);
    wanted_crimes_unknown.store(0, std::memory_order_relaxed);
    wanted_cleared.store(0, std::memory_order_relaxed);
    wanted_blocked.store(0, std::memory_order_relaxed);
    // Never both: the one being left goes off before the other comes on.
    hide_identity.store(false, std::memory_order_relaxed);
    never_wanted.store(false, std::memory_order_relaxed);
    if (wanted == wanted_setting::unidentified) {
        hide_identity.store(true, std::memory_order_relaxed);
    } else if (wanted == wanted_setting::never) {
        never_wanted.store(true, std::memory_order_relaxed);
    }
    wanted_now = wanted;
    switch (wanted) {
    case wanted_setting::normal:
        set_status(tone::good, "Wanted: Normal");
        break;
    case wanted_setting::unidentified:
        set_status(tone::good, "Wanted: Hide Clothes and Face. Police cannot learn your face or clothes");
        break;
    case wanted_setting::never:
        set_status(tone::good, skipped
            ? "Wanted: Never wanted. Hide Clothes and Face skipped, the police already know you"
            : "Wanted: Never wanted. Your crimes are not filed");
        break;
    }
}

// Left/Right stop at the ends; Enter goes round.
// Enter on the "Set wanted level" row.
void request_wanted_level() {
    if (!wanted_level_bound) {
        set_status(tone::bad, "Set wanted level locked: crime code does not match build 6AF783D4");
        return;
    }
    if (wanted_level_now < 0) {
        set_status(tone::bad, "No local player yet");
        return;
    }
    if (wanted_level_choice <= wanted_level_now) {
        set_status(tone::info, "You are at level %d already. This row only raises; Never wanted takes stars away",
            wanted_level_now);
        return;
    }
    if (wanted_now != wanted_setting::normal) {
        set_status(tone::bad, "Put the Wanted row on Normal first; its other settings take the stars away again");
        return;
    }
    wanted_level_outcome.store(0, std::memory_order_relaxed);
    wanted_level_request.store(wanted_level_choice, std::memory_order_relaxed);
    log_line("Cheat Menu: wanted level %d asked for (now %d, score %d)", wanted_level_choice, wanted_level_now,
        wanted_score_now);
}

// Menu thread, every frame: reports what the title thread did with the request.
void report_wanted_level() {
    const int outcome = wanted_level_outcome.exchange(0, std::memory_order_relaxed);
    if (outcome == 1) {
        set_status(tone::good, "Wanted level raised to %d", wanted_level_choice);
        log_line("Cheat Menu: wanted level %d applied (score %d, crime filed %d, chase %d)", wanted_level_choice,
            wanted_level_score.load(std::memory_order_relaxed), wanted_level_filed.exchange(0, std::memory_order_relaxed),
            wanted_level_chase.load(std::memory_order_relaxed));
    } else if (outcome == 3) {
        set_status(tone::info, "Your wanted score is at level %d or above already", wanted_level_choice);
    } else if (outcome == 2) {
        set_status(tone::bad, "The game has no wanted level %d", wanted_level_choice);
        log_line("Cheat Menu: wanted level %d has no score", wanted_level_choice);
    }
}

void step_wanted_setting(int direction, bool wrap) {
    int next = static_cast<int>(wanted_now) + (direction < 0 ? -1 : 1);
    if (wrap) {
        next = (next + 3) % 3;
    } else if (next < 0 || next > 2) {
        return;
    }
    set_wanted_setting(static_cast<wanted_setting>(next), direction);
}

void toggle_unlimited_ammo() {
    if (!ammo_bound) {
        set_status(tone::bad, "Unlimited ammo locked: ammo code does not match build 6AF783D4");
        return;
    }
    const bool on = !unlimited_ammo.load(std::memory_order_relaxed);
    if (on) {
        ammo_held.store(0, std::memory_order_relaxed);
        ammo_seen.store(0, std::memory_order_relaxed);
        ammo_ped_timer = 0.0f;
    }
    unlimited_ammo.store(on, std::memory_order_relaxed);
    set_status(tone::good, on ? "Unlimited ammo ON: your own weapons stop counting down" : "Unlimited ammo OFF");
}

void toggle_jam_guns() {
    if (!ammo_bound) {
        set_status(tone::bad, "Jam their guns locked: ammo code does not match build 6AF783D4");
        return;
    }
    const bool on = !jam_guns.load(std::memory_order_relaxed);
    if (on) {
        ammo_jammed.store(0, std::memory_order_relaxed);
        ammo_seen.store(0, std::memory_order_relaxed);
        ammo_ped_timer = 0.0f;
    } else {
        log_line("Cheat Menu: jam their guns off; %u ammo writes emptied of %u seen",
            ammo_jammed.load(std::memory_order_relaxed), ammo_seen.load(std::memory_order_relaxed));
    }
    jam_guns.store(on, std::memory_order_relaxed);
    set_status(tone::good, on ? "Jam their guns ON: everyone else's gun runs dry" : "Jam their guns OFF");
}

void refresh_wallet() {
    wallet.valid = false;
    if (!money_bound || money_faulted || !local_player_ped()) {
        return;
    }
    int64_t cash = 0;
    int64_t bank = 0;
    int64_t stash = 0;
    int64_t total = 0;
    if (!guarded_balance(local_cash_rva, &cash) || !guarded_balance(local_bank_rva, &bank) ||
        !guarded_balance(local_stash_rva, &stash) || !guarded_balance(local_total_rva, &total)) {
        money_faulted = true;
        set_status(tone::bad, "Money disabled: reading the wallet faulted (see gta6-mod-sdk.log)");
        return;
    }
    wallet.valid = true;
    wallet.cash = cash;
    wallet.stash = stash;
    // The title's total is cash + stash + every account currency; derive the account part from it.
    wallet.bank = (std::max)(bank, total - cash - stash);
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

bool write_world_time() {
    if (!world_clock_bound) {
        set_status(tone::bad, "World time locked: title clock binding did not validate");
        return false;
    }
    const std::array<uint32_t, 2> values = {static_cast<uint32_t>(world_hour), 0}; // hour:00
    if (!host_api->write_memory(image_base + world_hour_rva, values.data(), sizeof(values))) {
        set_status(tone::bad, "World time write failed: title clock page is unavailable");
        return false;
    }
    return true;
}

struct sector_row {
    float x;
    float y;
    float z;
    int16_t sector_x;
    int16_t sector_y;
};
static_assert(sizeof(sector_row) == 16);

void teleport_to_waypoint() {
    if (!image_supported) {
        set_status(tone::bad, "Teleport locked: unsupported title build");
        return;
    }
    std::array<float, 3> waypoint{};
    if (!host_api->read_memory(image_base + waypoint_rva, waypoint.data(), sizeof(waypoint))) {
        set_status(tone::bad, "Teleport: waypoint is unreadable");
        return;
    }
    if (waypoint[0] == 0.0f && waypoint[1] == 0.0f) {
        set_status(tone::bad, "No waypoint set: place one on the map first");
        return;
    }

    uintptr_t entity = 0;
    uintptr_t controller = 0;
    if (!local_player_body(&entity, &controller)) {
        set_status(tone::bad, "Teleport: no local player yet; load into story mode first");
        return;
    }
    world_position entity_world{};
    world_position controller_world{};
    std::array<float, 3> capsule{};
    if (!read_matrix_world(entity + entity_matrix_offset, &entity_world) ||
        !read_matrix_world(controller + controller_matrix_offset, &controller_world) ||
        !host_api->read_memory(controller + controller_capsule_offset, capsule.data(), sizeof(capsule))) {
        set_status(tone::bad, "Teleport blocked: player body failed validation");
        return;
    }
    // On foot the controller and capsule sit on the entity; anything else (vehicle, scripted
    // animation, cutscene) has another owner of the position, so leave it alone.
    const auto distance_2d = [](float ax, float ay, float bx, float by) {
        return std::sqrt((ax - bx) * (ax - bx) + (ay - by) * (ay - by));
    };
    if (distance_2d(entity_world.x, entity_world.y, controller_world.x, controller_world.y) > 1.0f ||
        distance_2d(entity_world.x, entity_world.y, capsule[0], capsule[1]) > 1.0f) {
        set_status(tone::bad, "Teleport works on foot only (vehicle or animation detected)");
        return;
    }

    const float target_x = waypoint[0];
    const float target_y = waypoint[1];
    const float target_z = waypoint[2] + teleport_height;
    const long sector_x = std::lround(target_x / sector_size);
    const long sector_y = std::lround(target_y / sector_size);
    if (sector_x < INT16_MIN || sector_x > INT16_MAX || sector_y < INT16_MIN || sector_y > INT16_MAX) {
        set_status(tone::bad, "Teleport: waypoint is outside the world");
        return;
    }
    const sector_row row = {
        target_x - static_cast<float>(sector_x) * sector_size,
        target_y - static_cast<float>(sector_y) * sector_size,
        target_z,
        static_cast<int16_t>(sector_x),
        static_cast<int16_t>(sector_y),
    };
    const std::array<float, 3> capsule_target = {target_x, target_y, target_z + (capsule[2] - entity_world.z)};
    if (!host_api->write_memory(entity + entity_position_offset, &row, sizeof(row)) ||
        !host_api->write_memory(controller + controller_position_offset, &row, sizeof(row)) ||
        !host_api->write_memory(controller + controller_capsule_offset, capsule_target.data(), sizeof(capsule_target))) {
        set_status(tone::bad, "Teleport write failed: player body page is not writable");
        return;
    }
    const float distance = distance_2d(entity_world.x, entity_world.y, target_x, target_y);
    log_line("Cheat Menu: teleport (%.2f, %.2f, %.2f) -> (%.2f, %.2f, %.2f), %.0f m",
        entity_world.x, entity_world.y, entity_world.z, target_x, target_y, target_z, distance);
    set_status(tone::good, "Teleported %.0f m to the waypoint (%.0f, %.0f, %.0f)", distance, target_x, target_y, target_z);
}

void add_money() {
    if (!money_bound) {
        set_status(tone::bad, "Money locked: wallet bindings did not validate for this build");
        return;
    }
    if (money_faulted) {
        set_status(tone::bad, "Money disabled after a fault; restart the game to retry");
        return;
    }
    const uintptr_t ped = local_player_ped();
    if (!ped) {
        set_status(tone::bad, "Money: no local player yet; load into story mode first");
        return;
    }

    money_scan scan{};
    scan.lookup = title_function<item_lookup_fn>(item_lookup_rva);
    const int result = guarded_collect_money(ped, cash_currency_hash, &scan);
    if (result == 3) {
        money_faulted = true;
        set_status(tone::bad, "Money disabled: wallet scan faulted (see gta6-mod-sdk.log)");
        return;
    }
    if (result == 1) {
        set_status(tone::bad, "Money: player inventory is not ready yet; try again in a moment");
        return;
    }
    if (result == 2) {
        set_status(tone::bad, "Money: cash currency is not registered yet; try again in a moment");
        return;
    }
    if (scan.count == 0) {
        set_status(tone::bad, "Money: the player holds no cash item (cash is $0?). Pick up or earn any cash first");
        return;
    }

    const uintptr_t item = scan.items[0];
    uintptr_t definition = 0;
    uint32_t type_hash = 0;
    int64_t before = 0;
    if (!host_api->read_memory(item + item_definition_offset, &definition, sizeof(definition)) || !definition ||
        !host_api->read_memory(definition + definition_hash_offset, &type_hash, sizeof(type_hash)) ||
        type_hash != money_item_hash ||
        !host_api->read_memory(item + item_quantity_offset, &before, sizeof(before)) || !plausible_balance(before)) {
        set_status(tone::bad, "Money blocked: cash item failed validation (type %08X)", type_hash);
        return;
    }

    const int64_t after = (std::min)(max_cash, before + static_cast<int64_t>(money_amount));
    if (after == before) {
        set_status(tone::info, "Cash is already at the %lld cap", static_cast<long long>(max_cash));
        return;
    }
    if (!host_api->write_memory(item + item_quantity_offset, &after, sizeof(after))) {
        set_status(tone::bad, "Money write failed: cash item page is not writable");
        return;
    }

    // Re-read every balance through the title, then post the HUD update exactly as the title's
    // wallet-changed handler (00B7C840) does, so the on-screen cash and bank refresh.
    int64_t game_cash = -1;
    int64_t game_bank = 0;
    int64_t game_stash = 0;
    int64_t game_total = 0;
    bool hud_posted = false;
    if (guarded_balance(local_cash_rva, &game_cash) && guarded_balance(local_bank_rva, &game_bank) &&
        guarded_balance(local_stash_rva, &game_stash) && guarded_balance(local_total_rva, &game_total)) {
        hud_posted = guarded_wallet_hud_update(game_total, game_cash, game_stash, game_bank);
    }
    log_line(
        "Cheat Menu: ped=%p cash items=%u item=%p qty %lld -> %lld, title cash=%lld bank=%lld stash=%lld total=%lld, "
        "HUD update %s",
        reinterpret_cast<void*>(ped),
        scan.count,
        reinterpret_cast<void*>(item),
        static_cast<long long>(before),
        static_cast<long long>(after),
        static_cast<long long>(game_cash),
        static_cast<long long>(game_bank),
        static_cast<long long>(game_stash),
        static_cast<long long>(game_total),
        hud_posted ? "posted" : "FAILED");

    char before_text[48];
    char after_text[48];
    format_money(before_text, sizeof(before_text), before);
    format_money(after_text, sizeof(after_text), after);
    if (game_cash >= 0 && game_cash != after && scan.count == 1) {
        set_status(tone::bad, "Cash item %s -> %s, but the game reports %lld", before_text, after_text,
            static_cast<long long>(game_cash));
    } else {
        // The posted wallet message does not redraw the HUD counter; a real transaction does.
        set_status(tone::good, "Cash %s -> %s (HUD counter updates on your next purchase)", before_text, after_text);
    }
    wallet_refresh_timer = 0.0f;
}

bool horizontal_was_press = false; // the last Left/Right was a fresh press, not a repeat

void adjust_selected(int direction, bool large_step) {
    switch (selected_item) {
    case idx_wanted:
        if (horizontal_was_press) { // one step for each press; holding the key does not spin through
            step_wanted_setting(direction, false);
        }
        break;
    case idx_wanted_level:
        wanted_level_choice = std::clamp(wanted_level_choice + direction, 1, wanted_level_max);
        break;
    case idx_time:
        world_hour = (world_hour + direction + 24) % 24;
        break;
    case idx_money: {
        const int step = large_step ? money_step_large : money_step_small;
        money_amount = std::clamp(money_amount + direction * step, money_step_small, money_amount_max);
        break;
    }
    case idx_weapon: {
        if (!weapon_count) {
            break;
        }
        const size_t step = (std::min)(large_step ? static_cast<size_t>(10) : static_cast<size_t>(1), weapon_count);
        selected_weapon = (selected_weapon + weapon_count + (direction > 0 ? step : weapon_count - step)) % weapon_count;
        break;
    }
    case idx_spawn:
        if (loaded_model_count) {
            selected_model = (selected_model + loaded_model_count + (direction > 0 ? 1 : loaded_model_count - 1)) %
                loaded_model_count;
        }
        break;
    default:
        break;
    }
}

void invoke_selected() {
    switch (items[selected_item].invoke) {
    case action::teleport:
        teleport_to_waypoint();
        refresh_player_position();
        break;
    case action::god_mode:
        toggle_god_mode();
        break;
    case action::wanted_mode:
        step_wanted_setting(1, true);
        break;
    case action::set_wanted_level:
        request_wanted_level();
        break;
    case action::unlimited_ammo:
        toggle_unlimited_ammo();
        break;
    case action::jam_guns:
        toggle_jam_guns();
        break;
    case action::add_money:
        add_money();
        break;
    case action::give_weapon:
        request_weapon();
        break;
    case action::spawn_vehicle:
        request_spawn();
        break;
    case action::set_world_time:
        if (write_world_time()) {
            set_status(tone::good, "Time set to %02d:00", world_hour);
        }
        break;
    }
}

// Left/Right with hold-to-repeat.
int horizontal_input(const victory_mod_frame* frame) {
    horizontal_was_press = false;
    int direction = 0;
    if (frame->key_pressed(VK_LEFT)) {
        direction = -1;
    } else if (frame->key_pressed(VK_RIGHT)) {
        direction = 1;
    }
    if (direction != 0) {
        horizontal_was_press = true;
        repeat_direction = direction;
        repeat_timer = 0.4f;
        return direction;
    }
    const int held = frame->key_down(VK_LEFT) ? -1 : (frame->key_down(VK_RIGHT) ? 1 : 0);
    if (held == 0 || held != repeat_direction) {
        repeat_direction = 0;
        return 0;
    }
    repeat_timer -= frame->delta_seconds;
    if (repeat_timer > 0.0f) {
        return 0;
    }
    repeat_timer = 0.06f;
    return held;
}

// Row text split in a label (left) and a value (right-aligned); value is empty for plain actions.
void format_row(size_t index, char* label, size_t label_size, char* value, size_t value_size) {
    std::snprintf(label, label_size, "%s", items[index].label);
    value[0] = '\0';
    switch (index) {
    case idx_teleport:
        if (!image_supported) {
            std::snprintf(value, value_size, "LOCKED");
        }
        break;
    case idx_god:
        if (!god_mode_bound) {
            std::snprintf(value, value_size, "LOCKED");
        } else if (god_mode.load(std::memory_order_relaxed)) {
            std::snprintf(value, value_size, "ON  (%u/%u blocked)", damage_blocked.load(std::memory_order_relaxed),
                damage_seen.load(std::memory_order_relaxed));
        } else {
            std::snprintf(value, value_size, "OFF");
        }
        break;
    case idx_ammo:
        if (!ammo_bound) {
            std::snprintf(value, value_size, "LOCKED");
        } else if (unlimited_ammo.load(std::memory_order_relaxed)) {
            std::snprintf(value, value_size, "ON  (%u/%u held)", ammo_held.load(std::memory_order_relaxed),
                ammo_seen.load(std::memory_order_relaxed));
        } else {
            std::snprintf(value, value_size, "OFF");
        }
        break;
    case idx_jam:
        if (!ammo_bound) {
            std::snprintf(value, value_size, "LOCKED");
        } else if (jam_guns.load(std::memory_order_relaxed)) {
            std::snprintf(value, value_size, "ON  (%u emptied)", ammo_jammed.load(std::memory_order_relaxed));
        } else {
            std::snprintf(value, value_size, "OFF");
        }
        break;
    case idx_wanted:
        if (!wanted_bound) {
            std::snprintf(value, value_size, "LOCKED");
        } else if (wanted_now == wanted_setting::never) {
            std::snprintf(value, value_size, "<  Never wanted  (%u crimes, %u chases stopped)  >",
                wanted_crimes_dropped.load(std::memory_order_relaxed) + wanted_events_dropped.load(std::memory_order_relaxed),
                chases_ended.load(std::memory_order_relaxed));
        } else if (wanted_now == wanted_setting::unidentified) {
            std::snprintf(value, value_size, "<  Hide Clothes and Face  (%u wiped)  >",
                hide_blocked.load(std::memory_order_relaxed) + hide_cleared.load(std::memory_order_relaxed));
        } else if (wanted_level_now < 0) {
            std::snprintf(value, value_size, "<  Normal  >");
        } else {
            std::snprintf(value, value_size, wanted_police_engaged ? "<  Normal  (level %d, police on you)  >"
                : "<  Normal  (level %d)  >", wanted_level_now);
        }
        break;
    case idx_wanted_level:
        if (!wanted_level_bound) {
            std::snprintf(value, value_size, "LOCKED");
        } else if (wanted_level_now < 0) {
            std::snprintf(value, value_size, "<  %d  >", wanted_level_choice);
        } else {
            std::snprintf(value, value_size, "<  %d  (now %d)  >", wanted_level_choice, wanted_level_now);
        }
        break;
    case idx_money: {
        char money[48];
        format_money(money, sizeof(money), money_amount);
        if (!money_bound || money_faulted) {
            std::snprintf(value, value_size, "%s", money_faulted ? "DISABLED" : "LOCKED");
        } else {
            std::snprintf(value, value_size, "<  %s  >", money);
        }
        break;
    }
    case idx_weapon:
        if (!weapons_bound) {
            std::snprintf(value, value_size, "LOCKED");
        } else if (!weapon_count) {
            std::snprintf(value, value_size, "loading...");
        } else {
            std::snprintf(value, value_size, "<  %s  (%zu/%zu)  >", weapon_catalog[selected_weapon].name,
                selected_weapon + 1, weapon_count);
        }
        break;
    case idx_spawn:
        if (!vehicles_bound) {
            std::snprintf(value, value_size, "LOCKED");
        } else if (!loaded_model_count) {
            std::snprintf(value, value_size, "no model loaded");
        } else {
            const loaded_model& model = loaded_models[selected_model];
            if (model.name) {
                std::snprintf(value, value_size, "<  %s  (%zu/%zu)  >", model.name, selected_model + 1,
                    loaded_model_count);
            } else {
                std::snprintf(value, value_size, "<  model %u  (%zu/%zu)  >", model.id & 0x3FFFFF,
                    selected_model + 1, loaded_model_count);
            }
        }
        break;
    case idx_time:
        if (!world_clock_bound) {
            std::snprintf(value, value_size, "LOCKED");
        } else {
            std::snprintf(value, value_size, "<  %02d:00  >", world_hour);
        }
        break;
    default:
        break;
    }
}

float text_width(const victory_mod_frame* frame, float size, const char* text) {
    float width = 0.0f;
    float height = 0.0f;
    frame->measure_text(size, text, &width, &height);
    return width;
}

bool frame_has_rect(const victory_mod_frame* frame) {
    constexpr size_t required = offsetof(victory_mod_frame, draw_rect) + sizeof(frame->draw_rect);
    return frame->struct_size >= required && frame->draw_rect;
}

// ---------------------------------------------------------------------------
// Callbacks
// ---------------------------------------------------------------------------

constexpr const char* mod_version = "0.15.0";

// Shown for a few seconds after the mod is loaded, also with the menu closed. The marker in the
// process environment outlives the DLL, so a load after the first one is a hot reload (F9).
float load_notice_left = 0.0f;
bool load_notice_reload = false;
// F9 with nothing new to load leaves this mod running; say so a moment after the key.
float reload_wait = 0.0f;
float reload_nothing_left = 0.0f;

void VICTORY_MOD_CALL on_load(const victory_mod_host_api* host) {
    host_api = host;
    load_notice_reload = GetEnvironmentVariableA("CHEAT_MENU_LOADED", nullptr, 0) != 0;
    SetEnvironmentVariableA("CHEAT_MENU_LOADED", "1");
    load_notice_left = 6.0f;
    log_line("Cheat Menu %s loaded; press F5 to toggle", mod_version);
}

void VICTORY_MOD_CALL on_frame(const victory_mod_frame* frame) {
    const float delta = frame->delta_seconds;
    try_bind(delta);
    update_ammo(delta);
    update_wanted();
    report_wanted_level();
    log_wanted_changes();
    log_chase_notes();
    status_age += delta;
    report_spawn_result();
    report_weapon_result();
    update_weapon_check(delta);
    if (weapons_bound && !weapon_count) {
        weapon_catalog_timer -= delta;
        if (weapon_catalog_timer <= 0.0f) {
            weapon_catalog_timer = 2.0f; // until the item database is there (in game)
            build_weapon_catalog();
        }
    }

    if (!frame_has_input(frame)) {
        draw_text(frame, 24.0f, 24.0f, 20.0f, 0xFF7A7AFF, "Cheat Menu requires the extended input ABI");
        return;
    }
    // Slow frames (binding scans the title right after a load) must not eat the notice.
    const float notice_step = delta < 0.1f ? delta : 0.1f;
    if (frame->key_pressed(VK_F9)) {
        reload_wait = 1.0f;
    } else if (reload_wait > 0.0f) {
        reload_wait -= notice_step;
        if (reload_wait <= 0.0f) {
            reload_nothing_left = 4.0f;
        }
    }
    if (reload_nothing_left > 0.0f && load_notice_left <= 0.0f) {
        reload_nothing_left -= notice_step;
        char notice[96];
        std::snprintf(notice, sizeof(notice), "Hot reload: nothing new to load  (Cheat Menu %s)", mod_version);
        draw_text(frame, 24.0f, 24.0f, 22.0f, 0xFFD27AFF, notice);
    }
    if (load_notice_left > 0.0f) {
        load_notice_left -= notice_step;
        char notice[96];
        std::snprintf(notice, sizeof(notice), "%s  (Cheat Menu %s)",
            load_notice_reload ? "Hot reload complete" : "Cheat Menu loaded", mod_version);
        draw_text(frame, 24.0f, 24.0f, 22.0f, 0x76E6A7FF, notice);
    }
    if (frame->key_pressed(VK_F5)) {
        menu_open = !menu_open;
        wallet_refresh_timer = 0.0f;
    }
    if (!menu_open) {
        draw_text(frame, 24.0f, static_cast<float>(frame->height) - 36.0f, 18.0f, 0xA7B0C0FF, "F5  Cheat Menu");
        return;
    }

    if (frame->key_pressed(VK_UP)) {
        do {
            selected_item = selected_item == 0 ? items.size() - 1 : selected_item - 1;
        } while (!row_visible(selected_item));
    }
    if (frame->key_pressed(VK_DOWN)) {
        do {
            selected_item = (selected_item + 1) % items.size();
        } while (!row_visible(selected_item));
    }
    if (const int direction = horizontal_input(frame); direction != 0) {
        adjust_selected(direction, frame->key_down(VK_SHIFT) != 0);
    }
    if (frame->key_pressed(VK_RETURN)) {
        invoke_selected();
    }

    wallet_refresh_timer -= delta;
    if (wallet_refresh_timer <= 0.0f) {
        wallet_refresh_timer = 0.5f;
        refresh_wallet();
        refresh_player_position();
    }
    models_refresh_timer -= delta;
    if (models_refresh_timer <= 0.0f) {
        models_refresh_timer = 2.0f;
        refresh_loaded_models();
    }

    char wallet_line[160];
    if (wallet.valid) {
        // The HUD's "bank" is the title's currency A1768710 (local_stash_rva); the account
        // currencies behind local_bank_rva/local_total_rva are shown only when they hold money.
        char cash[48];
        char bank[48];
        format_money(cash, sizeof(cash), wallet.cash);
        format_money(bank, sizeof(bank), wallet.stash);
        if (wallet.bank > 0) {
            char accounts[48];
            format_money(accounts, sizeof(accounts), wallet.bank);
            std::snprintf(wallet_line, sizeof(wallet_line), "Cash %s     Bank %s     Accounts %s", cash, bank, accounts);
        } else {
            std::snprintf(wallet_line, sizeof(wallet_line), "Cash %s     Bank %s", cash, bank);
        }
    } else {
        std::snprintf(wallet_line, sizeof(wallet_line), "Wallet: %s",
            !money_bound ? "locked" : (money_faulted ? "disabled" : "no local player yet"));
    }
    char position_line[96];
    if (player_position_valid) {
        std::snprintf(position_line, sizeof(position_line), "Position  %.1f, %.1f, %.1f", player_position.x,
            player_position.y, player_position.z);
    } else {
        std::snprintf(position_line, sizeof(position_line), "Position  --");
    }
    const char* hint = "Up/Down select   Left/Right change (Shift x100)   Enter run   F5 close";

    // Centered panel sized to its content.
    constexpr float title_size = 30.0f;
    constexpr float info_size = 19.0f;
    constexpr float row_size = 24.0f;
    constexpr float row_height = 38.0f;
    constexpr float padding = 28.0f;
    float content_width = (std::max)({text_width(frame, title_size, "VICTORY CHEAT MENU"),
        text_width(frame, info_size, wallet_line), text_width(frame, info_size, position_line),
        text_width(frame, 16.0f, hint), text_width(frame, 18.0f, status), 420.0f});
    constexpr float description_size = 17.0f;
    for (size_t index = 0; index < items.size(); ++index) {
        if (row_visible(index)) { // every row's, so the panel keeps its width while the selection moves
            content_width = (std::max)(content_width, text_width(frame, description_size, items[index].description));
        }
    }
    for (const char* description : wanted_setting_descriptions) {
        content_width = (std::max)(content_width, text_width(frame, description_size, description));
    }
    for (size_t index = 0; index < items.size(); ++index) {
        if (!row_visible(index)) {
            continue;
        }
        char label[96];
        char value[96];
        format_row(index, label, sizeof(label), value, sizeof(value));
        content_width = (std::max)(content_width,
            text_width(frame, row_size, label) + text_width(frame, row_size, value) + 80.0f);
    }
    const float panel_width = content_width + padding * 2.0f;
    const float panel_height = padding * 2.0f + 44.0f + 56.0f + row_height * static_cast<float>(visible_row_count()) + 70.0f + 28.0f;
    const float left = std::floor((static_cast<float>(frame->width) - panel_width) * 0.5f);
    const float top = std::floor((static_cast<float>(frame->height) - panel_height) * 0.5f);
    const bool has_rect = frame_has_rect(frame);
    if (has_rect) {
        frame->draw_rect(left, top, panel_width, panel_height, 0x0B1220E6);
        frame->draw_rect(left, top, panel_width, 4.0f, 0x76E6A7FF);
    }

    const float x = left + padding;
    float y = top + padding;
    draw_text(frame, x, y, title_size, 0x76E6A7FF, "VICTORY CHEAT MENU");
    y += 44.0f;
    draw_text(frame, x, y, info_size, 0x93C5FDFF, wallet_line);
    y += 26.0f;
    draw_text(frame, x, y, info_size, 0xA7B0C0FF, position_line);
    y += 30.0f;

    for (size_t index = 0; index < items.size(); ++index) {
        if (!row_visible(index)) {
            continue;
        }
        char label[96];
        char value[96];
        format_row(index, label, sizeof(label), value, sizeof(value));
        const bool selected = index == selected_item;
        if (selected && has_rect) {
            frame->draw_rect(left + 12.0f, y - 6.0f, panel_width - 24.0f, row_height - 4.0f, 0x334155E6);
        }
        const uint32_t color = selected ? 0xFDE68AFF : 0xE2E8F0FF;
        draw_text(frame, x, y, row_size, color, label);
        if (value[0]) {
            draw_text(frame, left + panel_width - padding - text_width(frame, row_size, value), y, row_size, color, value);
        }
        y += row_height;
    }

    y += 6.0f;
    draw_text(frame, x, y, description_size, 0xCBD5E1FF, selected_item == idx_wanted
        ? wanted_setting_descriptions[static_cast<int>(wanted_now)] : items[selected_item].description);
    y += 28.0f + 4.0f;
    uint32_t color = status_tone == tone::good ? 0x86EFACFF : (status_tone == tone::bad ? 0xFCA5A5FF : 0xFDE68AFF);
    if (status_age < 0.25f) {
        color = 0xFFFFFFFF; // flash so every Enter press is visibly acknowledged
    }
    draw_text(frame, x, y, 18.0f, color, status);
    y += 30.0f;
    draw_text(frame, x, y, 16.0f, 0x94A3B8FF, hint);
}

void VICTORY_MOD_CALL on_unload() {
    spawn_pending.store(false, std::memory_order_release); // hooks stay live until the host removes them
    unlimited_ammo.store(false, std::memory_order_relaxed); // the hooks pass everything through
    jam_guns.store(false, std::memory_order_relaxed);
    never_wanted.store(false, std::memory_order_relaxed);
    hide_identity.store(false, std::memory_order_relaxed);
    wanted_now = wanted_setting::normal;
    if (host_api) {
        host_api->log(VICTORY_MOD_LOG_INFO, "Cheat Menu unloaded");
    }
    host_api = nullptr;
}

const victory_mod_descriptor descriptor = {
    sizeof(victory_mod_descriptor),
    VICTORY_MOD_SDK_ABI_VERSION,
    "Cheat Menu",
    mod_version,
    on_load,
    on_frame,
    on_unload,
};

} // namespace

VICTORY_MOD_EXPORT const victory_mod_descriptor* VICTORY_MOD_CALL victory_mod_query() {
    return &descriptor;
}
