/**
*  yrpp-spawner
*
*  Copyright(C) 2023-present CnCNet
*
*  This program is free software: you can redistribute it and/or modify
*  it under the terms of the GNU General Public License as published by
*  the Free Software Foundation, either version 3 of the License, or
*  (at your option) any later version.
*
*  This program is distributed in the hope that it will be useful,
*  but WITHOUT ANY WARRANTY; without even the implied warranty of
*  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
*  GNU General Public License for more details.
*
*  You should have received a copy of the GNU General Public License
*  along with this program.If not, see <http://www.gnu.org/licenses/>.
*/

#pragma once

#include <GeneralDefinitions.h>

// Phase 1: the harness's first state-mutating verb.
//
// `move` injects a MegaMission EventClass into EventClass::OutList - the engine's
// own deterministic input path - so it is classified `stimulus-event`, not
// `setup-direct` (design section 7). Nothing here pokes object memory.
//
// Four hazards this file exists to handle, each measured or decompile-proven:
//
//  1. SINGLE-PLAYER ONLY. Any state write changes the frame CRC and desyncs
//     multiplayer (design section 11). Refuse unless GameMode is Campaign(0) or
//     Skirmish(5) - the same test the engine's own modal pumps use at 0x62312A.
//
//  2. OutList OVERFLOW IS A SILENT DROP. It is a QueueClass<EventClass,128>;
//     Add() returns false when full and does nothing else. Reporting `executed`
//     for a dropped order would be the worst available failure, so the return is
//     always checked.
//
//  3. EVENTS FOR OTHER HOUSES LEAK. An event for a house not controlled at this
//     machine never executes AND is never popped - SP never compacts DoList - so
//     they accumulate to a 16,384 cap. Always issue for
//     HouseClass::CurrentPlayer.
//
//  4. DEAD OBJECTS ARE STILL IN THE ARRAY. RemoveAllInactive runs AFTER the
//     dispatch hook at 0x55DDA0, so a deleted unit is still present and
//     findable. `target-expired` therefore tests the object's own liveness
//     flags, never lookup success.
//
// Handles are AbstractClass::UniqueID, resolved fresh on EVERY command. A raw
// pointer is never retained across frames (design section 9).

enum class OrderResult
{
	Ok,
	TargetExpired,
	NotSinglePlayer,
	QueueFull,
	NoPlayerHouse,
	BadCell,
	// Phase 3 (`attack`) only. `Attack` resolves TWO handles, so one shared
	// `TargetExpired` would make the two misses indistinguishable and leave a
	// failed capture undiagnosable without guessing which uid was stale
	// (design section 3.1 requires them distinguishable).
	AttackerExpired,
	// Phase 3 only. `attack <uid> <uid>`: an object cannot attack itself, so
	// this is a script error the harness can see BEFORE queueing. Queueing it
	// would earn an `attack-queued` ack for an event the engine discards - the
	// one overclaiming ack that is cheap to prevent from this side.
	SelfTarget,
	// `attackmove` only: the techno's CanAttackOnTheMove (vslot 304) is false,
	// so the click would not promote Move/Attack to AttackMove.
	CannotAttackMove,
	// `plan-commit` only: planning mode (0xAC4CF4) is off, so 0x637A10 sends nothing.
	NotPlanning,
	// `select` only: a uid that names no live techno. Checked for every uid
	// before the selection is touched, so a refusal changes nothing.
	NoObject,
	// `select` only: a techno the local player (HouseClass::CurrentPlayer) does
	// not own.
	NotLocal,
	// `select` only: CanBeSelected (vslot 78) is false, the click's own guard
	// at 0x4ABDF5 before it clears and selects.
	NotSelectable,
	// `select` only: no uid, more than MaxSelect, or one uid twice.
	BadSelectList,
	// `team`, `team-select`, `team-add`: the number is not 1..10.
	BadTeam,
};

// Phase 2: `spawn`, the harness's second state-mutating verb, and the first
// that creates rather than orders an object.
//
// Built strictly on the creation/ownership/placement/teardown path pinned in
// specs/notes/object-creation-teardown.md (Task 9). Two of that note's
// findings shape this directly:
//
//  1. INFANTRY AND UNITS ONLY. InfantryClass's construction chain was traced
//     end to end, and UnitClass's array append is pinned since (ratwo
//     specs/UnitClass__ctor_0x007353c0.md); AircraftClass's never was. An
//     aircraft or building type name is UnsupportedType - an explicit
//     rejection, never a guess at an unpinned layout.
//
//  2. NO STABLE ENGINE UID. TechnoClass::Array's index is NOT a stable
//     identity - RemoveIndex (0x0063F000) is a shift-compaction, so every
//     deletion shifts every later index (the note's Sec.5). The label bound
//     to a spawned object is therefore AbstractClass::UniqueID: assigned
//     once per object, monotonically, by IRTTIInfo::Create_ID, and never
//     recycled - the same handle `move` already uses, and the only one the
//     note found that survives other objects' deaths.
//
// A rejected spawn (bad cell, unknown/unsupported type, allocation failure)
// leaves nothing behind. A spawn that allocates and constructs but fails to
// place (Unlimbo returns false) is NOT leaked: Limbo() is called
// unconditionally before delete (safe no-op on an object never unlimboed;
// specs/ObjectClass__Limbo_0x005f4d30.md Sec.4 step 1 - the note's Sec.6
// terminal-outcome rule, since the destructor chain was not confirmed to
// call Limbo() on its own).
enum class SpawnResult
{
	Ok,
	NotSinglePlayer,
	NoPlayerHouse,
	BadCell,
	UnknownType,
	UnsupportedType,
	AllocationFailed,
	PlacementRejected,
};

// The superweapon verbs: grant, fire, sw-state.
enum class SwResult
{
	Ok,
	NotSinglePlayer,
	NoPlayerHouse,
	UnknownType,
	BadCell,
	QueueFull,
};

// SuperClass fields read back for the ack.
struct SuperState
{
	int Index;
	bool Present;
	bool Ready;
	bool OneTime;
	bool OnHold;
	int TimeLeft;
};

// The production verbs: produce, suspend, abandon, place, build-state.
enum class ProdResult
{
	Ok,
	NotSinglePlayer,
	NoPlayerHouse,
	UnknownType,
	BadCell,
	QueueFull,
	NoFactory,
};

// The player's factory building an object of a type, read back for the ack.
struct BuildState
{
	int Progress;
	bool OnHold;
	bool Suspended;
	unsigned int Uid;
};

class HarnessOrders
{
public:
	// Order the unit identified by `uid` to move to map cell (cellX, cellY).
	static OrderResult Move(unsigned int uid, int cellX, int cellY);

	// Spawn an InfantryClass, UnitClass or BuildingClass of `typeName` (a rules.ini ID, e.g.
	// "E1", "MTNK", "DEST"; a ship needs a water cell), owned
	// by HouseClass::CurrentPlayer, unlimboed at map cell (cellX, cellY). On
	// SpawnResult::Ok, `*outUid` receives the new object's
	// AbstractClass::UniqueID - the harness's label binding for it.
	static SpawnResult Spawn(const char* typeName, int cellX, int cellY, unsigned int* outUid);

	// Order the techno identified by `uid` to attack the techno identified by
	// `targetUid`. Structurally `Move` with two of the six MegaMission fields
	// swapped (design section 3.1): Mission::Attack instead of Mission::Move,
	// the resolved target in the `target` slot instead of a cell in `dest`.
	// Every one of Move's four hazards above applies unchanged and is handled
	// by the same code.
	//
	// ACK IS NOT EXECUTION. A successful return means EventClass::OutList.Add
	// accepted a MegaMission event and NOTHING MORE. The engine may still
	// refuse the mission after the event pops - a neutral-owned target is the
	// known case, and EventType::AreaAttack shows the engine draws
	// distinctions this path does not model. The success token is therefore
	// `attack-queued`, never `attack-executed`; whether the attacker actually
	// fired must be read from a channel that observes the game (a snapshot,
	// DAMAGEDUMP, or the sync dump), never from this ack.
	static OrderResult Attack(unsigned int uid, unsigned int targetUid);

	// Force-fire at the ground: the same event with a cell as its target.
	static OrderResult AttackCell(unsigned int uid, int cellX, int cellY);

	// `capture <uid> <target>`: a MegaMission with Mission::Capture and the
	// target in the DESTINATION slot - what FootClass's click arm for Action 9
	// queues (0x004d7731: ClickedMission(8, none, obj, none)), the action
	// InfantryClass::MouseOverObject returns for an Occupier over a building
	// CanBeOccupiedBy accepts. InfantryClass::UpdatePosition garrisons only on
	// mission 8 (0x0051967f). Same ack rule: QUEUED only; whether it garrisoned
	// is read from the sync dump.
	static OrderResult Capture(unsigned int uid, unsigned int targetUid);

	// `enter <uid> <building>`: a MegaMission with Mission::Enter and the
	// building in the DESTINATION slot - what FootClass's click arm queues for
	// Action 3 (Enter), the action UnitClass::MouseOverObject returns for a
	// damaged vehicle over its own service depot. Same ack rule: QUEUED only.
	static OrderResult Enter(unsigned int uid, unsigned int targetUid);

	// `grind <uid> <grinder>`: a MegaMission with Mission::Eaten and the
	// grinder in the DESTINATION slot - FootClass's click arm for Action 0xB
	// (0x004d776f push 9, the grinder third), what UnitClass::MouseOverObject
	// returns for a vehicle over a Grinding building. Enter (7) is refused
	// there: UnitClass::CanEnterCell admits only Eaten. QUEUED only.
	static OrderResult Grind(unsigned int uid, unsigned int targetUid);

	// Phase 4: the single-target EventClass family - Sell, Repair, Deploy,
	// Idle, Scatter, PowerOn and PowerOff. One shape for all seven: Type at
	// +0, HouseIndex at +2, Frame at +3 and a 5-byte TargetClass at +7 - what
	// the engine's own 0x4C65E0 constructor writes (the .cpp says why that
	// exact call is not made). EventClass::Execute's per-type arm re-resolves the target through
	// TargetClass::As_Techno / As_Building and applies its own guards (Sell
	// requires the event's house to own the object; PowerOn/PowerOff refuse
	// unless the type has PowerDrain > 0 or Powered=yes, via GoOnline /
	// GoOffline's own early-out), so exactly attack's rule holds: the ack says
	// QUEUED, and whether anything happened is read from the sync dump.
	//
	// Every one of Move's four hazards applies unchanged and is handled by the
	// same code path.
	static OrderResult TargetEvent(unsigned int uid, EventType type);

	// `damage <uid> <hp>`: NOT an event. Calls the object's own virtual
	// ReceiveDamage with IgnoreDefenses set - so `hp` lands unmodified by
	// armor, veterancy or the friendly-fire pre-pass - from the probe hook,
	// which is where `spawn` constructs: after the frame's logic and before
	// the checksum. Warhead is Rules->C4Warhead, attacker none, attacking
	// house CurrentPlayer. On Ok, `*before` / `*after` receive Health read
	// either side of the call; a kill reads `after` as 0 with the object still
	// in TechnoClass::Array (hazard 4 - the reap has not run yet).
	static OrderResult Damage(unsigned int uid, int hp, int* before, int* after);

	// `grant <SWTYPE> [ready]`: NOT an event, like spawn. SuperClass::Grant on
	// HouseClass::CurrentPlayer's Supers[SuperWeaponTypeClass::FindIndex],
	// one-time (a repeating grant is revoked without a building), unannounced,
	// not on hold - a trigger's
	// "give superweapon" without a building. With `ready`, SetReadiness(true)
	// skips the charge; without it the weapon charges over its own
	// RechargeTime. `*state` receives the post-call SuperState.
	static SwResult Grant(const char* typeName, bool ready, SuperState* state);

	// `fire <SWTYPE> <x>,<y>`: an EventType::SpecialPlace event (the 0x4C6B60
	// constructor: house, type, SW index, cell) - what a sidebar click and a
	// map click queue. Same ack rule as attack: QUEUED only. Execute's arm
	// refuses a weapon that is not present or not ready; that is read from
	// the sync dump, not here. `*state` is read at queue time. The
	// Chronosphere is two fires: ChronoSphereSpecial at the source, then
	// ChronoWarpSpecial at the destination once the game has armed it.
	static SwResult Fire(const char* typeName, int cellX, int cellY, SuperState* state);

	// `sw-state <SWTYPE>`: read-only. `*state` receives the weapon's fields.
	static SwResult State(const char* typeName, SuperState* state);

	// `produce|suspend|abandon <TYPE>`: a Produce, Suspend or Abandon event,
	// the 0x4C6970 constructor (house, type, rtti, heap id, naval) a sidebar
	// cameo click queues, with the TYPE's own rtti and heap id. Same ack rule
	// as attack: QUEUED only.
	static ProdResult Production(const char* typeName, EventType type);

	// `place <TYPE> [x,y]`: a Place event, the 0x4C6AE0 constructor. With a
	// cell, the object's rtti and the type's heap id, as the map click that
	// places a finished building queues (0x4ABB55). Without one, heap id -1
	// and cell (-1,-1), what releasing a finished unit or infantry queues.
	static ProdResult Place(const char* typeName, bool hasCell, int cellX, int cellY);

	// `build-state <TYPE>`: read-only. The first factory of the player's whose
	// Object is a TYPE; NoFactory when none is building one.
	static ProdResult Build(const char* typeName, BuildState* state);

	static const char* ResultReason(ProdResult result);

	// `sellcell <x>,<y>`: a SellCell event, the 0x4C6650 constructor.
	static OrderResult SellCell(int cellX, int cellY);

	// `guard <uid>`: a MegaMission with Mission::Guard and nothing else.
	static OrderResult Guard(unsigned int uid);

	// `guard <uid> <target>` and `guard <uid> <x>,<y>`: the Control and Alt
	// click, a MegaMission with Mission::Area_Guard and the object or the cell
	// in the TARGET slot (0x4D75DA on an object, 0x4D7E79 on a cell).
	static OrderResult GuardObject(unsigned int uid, unsigned int targetUid);
	static OrderResult GuardCell(unsigned int uid, int cellX, int cellY);

	// `attackmove <uid> <target>` and `attackmove <uid> <x>,<y>`: the
	// Control+Shift click. 0x0070F0B0 turns Action 5 into 0x3F and Action 1
	// into 0x3E; FootClass's click arm (0x004D74E0) sends them to
	// ClickedMission (0x006FFBE0) as Attack (object in TARGET) or Move (cell in
	// DESTINATION), which promotes either to Mission::AttackMove when the
	// techno's CanAttackOnTheMove holds, then queues the MegaMission through
	// 0x00646E90. Refused, not demoted, when it does not hold.
	static OrderResult AttackMoveObject(unsigned int uid, unsigned int targetUid);
	static OrderResult AttackMoveCell(unsigned int uid, int cellX, int cellY);

	// Waypoint (planning) mode, as the PlanningMode button drives it.
	// `plan <uid> <x>,<y>` / `plan <uid> <target>`: enters the mode the way the
	// button's press does (0x00731A50) when it is off, then queues what a click
	// queues there (ClickedMission's planning arm, 0x006FFC1D): a MegaMission,
	// Move with the cell in DESTINATION or Attack with the object in TARGET,
	// PlanningState Adding (+0x1D = 1, 0x00637DD0).
	static OrderResult PlanCell(unsigned int uid, int cellX, int cellY);
	static OrderResult PlanObject(unsigned int uid, unsigned int targetUid);
	// `plan-connect <uid> <x>,<y>|<target>`: PlanConnect (0x2A, 0x0063AD50):
	// the techno, then the node's own target (0x0063B050 reads it).
	static OrderResult PlanConnectCell(unsigned int uid, int cellX, int cellY);
	static OrderResult PlanConnectObject(unsigned int uid, unsigned int targetUid);
	// `plan-delete <x>,<y>|<target>`: PlanNodeDelete (0x2C, 0x00637D00), the
	// node's own target in the single-target slot.
	static OrderResult PlanDeleteCell(int cellX, int cellY);
	static OrderResult PlanDeleteObject(unsigned int targetUid);
	// `plan-commit`: the button's release, 0x00731A70 - PlanCommit (0x2B) from
	// 0x00637A10, the mode cleared. NotPlanning when the mode is off.
	static OrderResult PlanCommit();

	// `select <uid> [<uid>...]`: NOT an event. What a plain left click on an
	// own unit does in MouseClass's button-up handler (0x004AB9B0): clear the
	// selection with MapClass::UnselectAll (0x0048DC90, the call at 0x004ABE4A),
	// then Select (vslot 83, TechnoClass::Select 0x006FBFA0, the call at
	// 0x004ABE72); every further uid is the Select a Shift click adds
	// (0x004ABDBA, no clear). `*selected` receives how many Select calls
	// returned true, the measurement for the ack.
	static constexpr int MaxSelect = 64;
	static OrderResult Select(const unsigned int* uids, int count, int* selected);

	// The team keys, as their CommandClass objects run them: each Execute
	// (vslot 8) loads the command's team number from +4 into ECX and calls
	// the body. The numbers are 1..10 (the registration code from 0x00533140
	// stores 1..5 inline and 6..10 through the constructor 0x00535C00), and
	// the bodies compare Group (+0x214) with team - 1.
	// `team <n>`: Ctrl+digit, CreateTeamCommandClass (0x00535CC0) ->
	// 0x00731060. Every techno of the player's in group n-1 leaves it; every
	// selected one joins it.
	static OrderResult TeamCreate(int team);
	// `team-select <n>`: the digit, SelectTeamCommandClass (0x00536080) ->
	// 0x007311C0. Clears the selection (0x006DA740) and selects the player's
	// technos in group n-1; a repeat within 800 ms of real time with the
	// selection already exactly the team centres on it instead (0x007313A0).
	static OrderResult TeamSelect(int team);
	// `team-add <n>`: Shift+digit, AddTeamCommandClass (0x00536170) ->
	// 0x007314C0. Selects the team's members without clearing.
	static OrderResult TeamAdd(int team);

	static const char* ResultReason(SwResult result);

	// Ack `reason` token for a result. Never contains a space - the host parses
	// ack lines as whitespace-separated KEY=value tokens.
	static const char* ResultReason(OrderResult result);
	static const char* ResultReason(SpawnResult result);

	// Ack `reason` for an Attack result. A separate entry point rather than an
	// overload because the two verbs share OrderResult and differ ONLY on Ok:
	// ResultReason(Ok) is `move-queued`, which would be a false ack for an
	// attack. Every non-Ok arm delegates, so a new rejection reason is added
	// in exactly one place.
	static const char* AttackReason(OrderResult result);
	static const char* CaptureReason(OrderResult result);
	static const char* EnterReason(OrderResult result);
	static const char* GrindReason(OrderResult result);

private:
	static OrderResult TargetMission(unsigned int uid, unsigned int targetUid, Mission mission);
};
