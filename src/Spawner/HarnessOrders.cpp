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

#include "HarnessOrders.h"

#include <Utilities/Debug.h>
#include <EventClass.h>
#include <FootClass.h>
#include <HouseClass.h>
#include <SessionClass.h>
#include <TargetClass.h>
#include <GeneralDefinitions.h>
#include <InfantryTypeClass.h>
#include <InfantryClass.h>
#include <UnitTypeClass.h>
#include <BuildingTypeClass.h>
#include <TechnoTypeClass.h>
#include <MapClass.h>
#include <RulesClass.h>
#include <AircraftTypeClass.h>
#include <FactoryClass.h>
#include <SuperClass.h>
#include <SuperWeaponTypeClass.h>

namespace
{
	// Resolve a UniqueID to a LIVE techno.
	//
	// Linear over TechnoClass::Array. That is bounded by the array count and runs
	// only when a move command is actually consumed (at most MaxScanPerFrame per
	// invocation), not every frame - so it respects the bounded-work rule without
	// needing an index we would then have to keep coherent.
	TechnoClass* ResolveLive(unsigned int uid)
	{
		const int count = TechnoClass::Array.Count;
		for (int i = 0; i < count; ++i)
		{
			TechnoClass* pTechno = TechnoClass::Array.GetItem(i);
			if (!pTechno || pTechno->UniqueID != uid)
				continue;

			// Found it - but presence proves nothing here, because
			// RemoveAllInactive has not run yet this frame.
			if (!pTechno->IsAlive || pTechno->InLimbo || !pTechno->IsOnMap)
				return nullptr;

			return pTechno;
		}
		return nullptr;
	}

	bool IsSinglePlayer()
	{
		const GameMode mode = SessionClass::Instance.GameMode;
		return mode == GameMode::Campaign || mode == GameMode::Skirmish;
	}
}

OrderResult HarnessOrders::Move(unsigned int uid, int cellX, int cellY)
{
	if (!IsSinglePlayer())
	{
		Debug::Log("[HarnessOrders] Refusing move: GameMode=%d is not SP\n",
			static_cast<int>(SessionClass::Instance.GameMode));
		return OrderResult::NotSinglePlayer;
	}

	if (cellX < 0 || cellY < 0)
		return OrderResult::BadCell;

	HouseClass* pPlayer = HouseClass::CurrentPlayer;
	if (!pPlayer)
		return OrderResult::NoPlayerHouse;

	TechnoClass* pTechno = ResolveLive(uid);
	if (!pTechno)
		return OrderResult::TargetExpired;

	const CellStruct cell { static_cast<short>(cellX), static_cast<short>(cellY) };

	const TargetClass src { static_cast<AbstractClass*>(pTechno) };
	const TargetClass dest { cell };
	const TargetClass none {};

	// MegaMission: (house, src, mission, target, dest, follow).
	const EventClass event(
		pPlayer->ArrayIndex,
		src,
		Mission::Move,
		none,     // no attack target
		dest,
		none);    // no follow-up

	// Checked, never fire-and-forget - overflow is a silent drop.
	if (!EventClass::OutList.Add(event))
	{
		Debug::Log("[HarnessOrders] OutList full; move for uid=%u DROPPED\n", uid);
		return OrderResult::QueueFull;
	}

	return OrderResult::Ok;
}

const char* HarnessOrders::ResultReason(OrderResult result)
{
	switch (result)
	{
	case OrderResult::Ok:              return "move-queued";
	case OrderResult::TargetExpired:   return "target-expired";
	case OrderResult::NotSinglePlayer: return "not-single-player";
	case OrderResult::QueueFull:       return "outlist-full";
	case OrderResult::NoPlayerHouse:   return "no-player-house";
	case OrderResult::BadCell:         return "bad-cell";
	case OrderResult::AttackerExpired: return "attacker-expired";
	case OrderResult::SelfTarget:      return "self-target";
	case OrderResult::CannotAttackMove: return "cannot-attack-move";
	case OrderResult::NotPlanning:     return "not-planning";
	case OrderResult::NoObject:        return "no-object";
	case OrderResult::NotLocal:        return "not-local";
	case OrderResult::NotSelectable:   return "not-selectable";
	case OrderResult::BadSelectList:   return "bad-select-list";
	case OrderResult::BadTeam:         return "bad-team";
	}
	return "unknown";
}

OrderResult HarnessOrders::Attack(unsigned int uid, unsigned int targetUid)
{
	return TargetMission(uid, targetUid, Mission::Attack);
}

OrderResult HarnessOrders::AttackCell(unsigned int uid, int cellX, int cellY)
{
	if (!IsSinglePlayer())
	{
		Debug::Log("[HarnessOrders] Refusing attack on a cell: GameMode=%d is not SP\n",
			static_cast<int>(SessionClass::Instance.GameMode));
		return OrderResult::NotSinglePlayer;
	}

	if (cellX < 0 || cellY < 0)
		return OrderResult::BadCell;

	HouseClass* pPlayer = HouseClass::CurrentPlayer;
	if (!pPlayer)
		return OrderResult::NoPlayerHouse;

	TechnoClass* pAttacker = ResolveLive(uid);
	if (!pAttacker)
		return OrderResult::AttackerExpired;

	const CellStruct cell { static_cast<short>(cellX), static_cast<short>(cellY) };

	const TargetClass src { static_cast<AbstractClass*>(pAttacker) };
	const TargetClass target { cell };
	const TargetClass none {};

	// The click arm at 0x4D80E9 sends (Attack, cell, null, null).
	const EventClass event(
		pPlayer->ArrayIndex,
		src,
		Mission::Attack,
		target,
		none,
		none);

	if (!EventClass::OutList.Add(event))
	{
		Debug::Log("[HarnessOrders] OutList full; attack on a cell for uid=%u DROPPED\n", uid);
		return OrderResult::QueueFull;
	}

	return OrderResult::Ok;
}

OrderResult HarnessOrders::Capture(unsigned int uid, unsigned int targetUid)
{
	return TargetMission(uid, targetUid, Mission::Capture);
}

OrderResult HarnessOrders::Enter(unsigned int uid, unsigned int targetUid)
{
	return TargetMission(uid, targetUid, Mission::Enter);
}

OrderResult HarnessOrders::Grind(unsigned int uid, unsigned int targetUid)
{
	return TargetMission(uid, targetUid, Mission::Eaten);
}

OrderResult HarnessOrders::TargetMission(unsigned int uid, unsigned int targetUid, Mission mission)
{
	if (!IsSinglePlayer())
	{
		Debug::Log("[HarnessOrders] Refusing mission=%d: GameMode=%d is not SP\n",
			static_cast<int>(mission), static_cast<int>(SessionClass::Instance.GameMode));
		return OrderResult::NotSinglePlayer;
	}

	// Checked before either lookup: with uid == targetUid both ResolveLive
	// calls succeed and the miss arms below can never report it, so this
	// would otherwise queue and earn an `attack-queued` ack.
	if (uid == targetUid)
		return OrderResult::SelfTarget;

	HouseClass* pPlayer = HouseClass::CurrentPlayer;
	if (!pPlayer)
		return OrderResult::NoPlayerHouse;

	// Two resolutions, two distinct misses. ResolveLive tests the object's own
	// liveness flags rather than lookup success, because RemoveAllInactive runs
	// AFTER the dispatch hook (hazard 4 in HarnessOrders.h) - a dead object is
	// still in TechnoClass::Array and still findable this frame.
	TechnoClass* pAttacker = ResolveLive(uid);
	if (!pAttacker)
		return OrderResult::AttackerExpired;

	TechnoClass* pTarget = ResolveLive(targetUid);
	if (!pTarget)
		return OrderResult::TargetExpired;

	const TargetClass src { static_cast<AbstractClass*>(pAttacker) };
	const TargetClass target { static_cast<AbstractClass*>(pTarget) };
	const TargetClass none {};

	// MegaMission: (house, src, mission, target, dest, follow). Against Move,
	// exactly two fields move - Mission::Attack for Mission::Move, and the
	// resolved target where Move put a cell in `dest`. `dest` is empty here:
	// an attack names an object, not a destination.
	//
	// Issued for HouseClass::CurrentPlayer, never the attacker's own house:
	// an event for a house not controlled at this machine never executes AND
	// is never popped (hazard 3), so a mis-addressed attack would leak. That
	// means an attacker the local player does not own will be refused by the
	// engine after the event pops - see the ack caveat in HarnessOrders.h.
	//
	// Capture carries the object in `dest` with no target, as the click arm
	// does. In `target` the engine attacks it instead (measured 2026-09-24,
	// ratwo harness-garrison-probe pass 1).
	const bool toDest = mission == Mission::Capture || mission == Mission::Enter
		|| mission == Mission::Eaten;
	const EventClass event(
		pPlayer->ArrayIndex,
		src,
		mission,
		toDest ? none : target,
		toDest ? target : none,
		none);    // no follow-up

	// Checked, never fire-and-forget - overflow is a silent drop (hazard 2).
	if (!EventClass::OutList.Add(event))
	{
		Debug::Log("[HarnessOrders] OutList full; mission=%d uid=%u -> uid=%u DROPPED\n",
			static_cast<int>(mission), uid, targetUid);
		return OrderResult::QueueFull;
	}

	return OrderResult::Ok;
}

const char* HarnessOrders::AttackReason(OrderResult result)
{
	// `attack-queued`, not `attack-executed`: OutList.Add succeeded and that
	// is the whole claim (HarnessOrders.h). Every other arm is shared with
	// Move and delegates, so a rejection reason exists in exactly one place.
	if (result == OrderResult::Ok)
		return "attack-queued";

	return ResultReason(result);
}

const char* HarnessOrders::EnterReason(OrderResult result)
{
	if (result == OrderResult::Ok)
		return "enter-queued";

	return ResultReason(result);
}

const char* HarnessOrders::GrindReason(OrderResult result)
{
	if (result == OrderResult::Ok)
		return "grind-queued";

	return ResultReason(result);
}

const char* HarnessOrders::CaptureReason(OrderResult result)
{
	if (result == OrderResult::Ok)
		return "capture-queued";

	return ResultReason(result);
}

OrderResult HarnessOrders::TargetEvent(unsigned int uid, EventType type)
{
	if (!IsSinglePlayer())
	{
		Debug::Log("[HarnessOrders] Refusing event type=%d: GameMode=%d is not SP\n",
			static_cast<int>(type), static_cast<int>(SessionClass::Instance.GameMode));
		return OrderResult::NotSinglePlayer;
	}

	HouseClass* pPlayer = HouseClass::CurrentPlayer;
	if (!pPlayer)
		return OrderResult::NoPlayerHouse;

	TechnoClass* pTechno = ResolveLive(uid);
	if (!pTechno)
		return OrderResult::TargetExpired;

	// The engine's own shape for these is the 0x4C65E0 constructor, (house,
	// type, TargetClass by value); YRpp declares it as (int id, int rtti) and
	// that overload is ambiguous against (int, const int&) for every argument
	// type, so this is the (house, type) constructor at 0x4C66C0 - same Type,
	// HouseIndex and Frame writes, payload untouched - followed by the one
	// payload write 0x4C65E0 would have made. Every single-target arm keeps
	// its TargetClass at +7, so Idle.Whom addresses all six.
	//
	// IsExecuted is set explicitly: neither constructor writes it, and
	// Execute_DoList skips an event whose byte reads true.
	EventClass event(pPlayer->ArrayIndex, type);
	event.IsExecuted = false;
	event.Idle.Whom = TargetClass { static_cast<AbstractClass*>(pTechno) };

	// Checked, never fire-and-forget - overflow is a silent drop (hazard 2).
	if (!EventClass::OutList.Add(event))
	{
		Debug::Log("[HarnessOrders] OutList full; event type=%d for uid=%u DROPPED\n",
			static_cast<int>(type), uid);
		return OrderResult::QueueFull;
	}

	return OrderResult::Ok;
}

OrderResult HarnessOrders::Damage(unsigned int uid, int hp, int* before, int* after)
{
	if (!IsSinglePlayer())
	{
		Debug::Log("[HarnessOrders] Refusing damage: GameMode=%d is not SP\n",
			static_cast<int>(SessionClass::Instance.GameMode));
		return OrderResult::NotSinglePlayer;
	}

	HouseClass* pPlayer = HouseClass::CurrentPlayer;
	if (!pPlayer)
		return OrderResult::NoPlayerHouse;

	TechnoClass* pTechno = ResolveLive(uid);
	if (!pTechno)
		return OrderResult::TargetExpired;

	*before = pTechno->Health;

	// Virtual, so the class's own override runs (InfantryClass, BuildingClass
	// and UnitClass each have one). IgnoreDefenses=true skips the armor and
	// friendly-fire pre-pass (specs/ObjectClass__ReceiveDamage_0x00701900.md
	// section 4.1), so `hp` is what the base clamps against Health.
	int damage = hp;
	pTechno->ReceiveDamage(&damage, 0, RulesClass::Instance->C4Warhead,
		nullptr, true, false, pPlayer);

	*after = pTechno->Health;
	return OrderResult::Ok;
}

SpawnResult HarnessOrders::Spawn(const char* typeName, int cellX, int cellY, unsigned int* outUid)
{
	if (!IsSinglePlayer())
	{
		Debug::Log("[HarnessOrders] Refusing spawn: GameMode=%d is not SP\n",
			static_cast<int>(SessionClass::Instance.GameMode));
		return SpawnResult::NotSinglePlayer;
	}

	if (cellX < 0 || cellY < 0)
		return SpawnResult::BadCell;

	HouseClass* pPlayer = HouseClass::CurrentPlayer;
	if (!pPlayer)
		return SpawnResult::NoPlayerHouse;

	const CellStruct cell { static_cast<short>(cellX), static_cast<short>(cellY) };
	if (!MapClass::Instance.CellExists(cell))
		return SpawnResult::BadCell;

	// Infantry, units and buildings (a building is placed with its
	// foundation's top-left at the cell, as a map's [Structures] entry is).
	// An aircraft ID is a distinct, explicit rejection.
	TechnoTypeClass* pType = InfantryTypeClass::Find(typeName);
	if (!pType)
		pType = UnitTypeClass::Find(typeName);
	if (!pType)
		pType = BuildingTypeClass::Find(typeName);
	if (!pType)
	{
		if (TechnoTypeClass::Find(typeName))
			return SpawnResult::UnsupportedType;
		return SpawnResult::UnknownType;
	}

	// Allocation + the full construction chain, the factory's own CreateObject:
	// InfantryTypeClass::CreateObject (0x00523B10) -> InfantryClass ctor
	// (0x00517A50), or UnitTypeClass::CreateObject (slot 35, 0x0074757c call)
	// -> UnitClass ctor (0x007353C0, which appends to the Unit array); both
	// reach FootClass (0x004D31E0) -> TechnoClass (0x006F2B40), which writes
	// Owner (+0x21C) and appends to the construction-time arrays before this
	// call returns (object-creation-teardown.md Sec.1, Sec.3). Allocation
	// failure leaves no trace (same note, the table's first row).
	ObjectClass* pObj = pType->CreateObject(pPlayer);
	if (!pObj)
		return SpawnResult::AllocationFailed;

	TechnoClass* pTechno = static_cast<TechnoClass*>(pObj);

	const CoordStruct coord = CellClass::Cell2Coord(cell);
	if (!pTechno->Unlimbo(coord, DirType::North))
	{
		// Constructed but never placed. Left alone, this stays in the
		// construction-time arrays "forever" (object-creation-teardown.md
		// Sec.7) - an orphan. Limbo() before delete is the note's Sec.6
		// terminal-outcome rule: a documented safe no-op on an object that
		// was never unlimboed (specs/ObjectClass__Limbo_0x005f4d30.md Sec.4
		// step 1), called unconditionally because the destructor chain was
		// not confirmed to call it on its own.
		pTechno->Limbo();
		delete pTechno;
		return SpawnResult::PlacementRejected;
	}

	// Success. UniqueID was assigned during construction (AbstractClass'
	// base ctor, reached from the TechnoClass ctor tail), so it is already
	// valid here - this is the harness's label binding (HarnessOrders.h).
	*outUid = pTechno->UniqueID;
	return SpawnResult::Ok;
}

const char* HarnessOrders::ResultReason(SpawnResult result)
{
	switch (result)
	{
	case SpawnResult::Ok:                return "spawned";
	case SpawnResult::NotSinglePlayer:   return "not-single-player";
	case SpawnResult::NoPlayerHouse:     return "no-player-house";
	case SpawnResult::BadCell:           return "bad-cell";
	case SpawnResult::UnknownType:       return "unknown-type";
	case SpawnResult::UnsupportedType:   return "unsupported-type";
	case SpawnResult::AllocationFailed:  return "allocation-failed";
	case SpawnResult::PlacementRejected: return "placement-rejected";
	}
	return "unknown";
}

namespace
{
	SwResult ResolveSuper(const char* typeName, HouseClass** outHouse, SuperClass** outSuper)
	{
		if (!IsSinglePlayer())
		{
			Debug::Log("[HarnessOrders] Refusing superweapon verb: GameMode=%d is not SP\n",
				static_cast<int>(SessionClass::Instance.GameMode));
			return SwResult::NotSinglePlayer;
		}

		HouseClass* pPlayer = HouseClass::CurrentPlayer;
		if (!pPlayer)
			return SwResult::NoPlayerHouse;

		const int idx = SuperWeaponTypeClass::FindIndex(typeName);
		if (idx < 0 || idx >= pPlayer->Supers.Count)
			return SwResult::UnknownType;

		*outHouse = pPlayer;
		*outSuper = pPlayer->Supers.GetItem(idx);
		return *outSuper ? SwResult::Ok : SwResult::UnknownType;
	}

	void ReadState(const SuperClass* pSuper, SuperState* state)
	{
		state->Index = pSuper->Type->ArrayIndex;
		state->Present = pSuper->IsPresent;
		state->Ready = pSuper->IsReady;
		state->OneTime = pSuper->IsOneTime;
		state->OnHold = pSuper->IsSuspended;
		state->TimeLeft = pSuper->RechargeTimer.GetTimeLeft();
	}
}

SwResult HarnessOrders::Grant(const char* typeName, bool ready, SuperState* state)
{
	HouseClass* pPlayer = nullptr;
	SuperClass* pSuper = nullptr;
	const SwResult r = ResolveSuper(typeName, &pPlayer, &pSuper);
	if (r != SwResult::Ok)
		return r;

	// one-time: HouseClass::UpdateSuperWeaponsUnfiltered takes a repeating grant
	// back within 100 frames when no building provides it (measured, sw-probe).
	pSuper->Grant(true, false, false);
	if (ready)
		pSuper->SetReadiness(true);

	ReadState(pSuper, state);
	return SwResult::Ok;
}

SwResult HarnessOrders::Fire(const char* typeName, int cellX, int cellY, SuperState* state)
{
	HouseClass* pPlayer = nullptr;
	SuperClass* pSuper = nullptr;
	const SwResult r = ResolveSuper(typeName, &pPlayer, &pSuper);
	if (r != SwResult::Ok)
		return r;

	if (cellX < 0 || cellY < 0)
		return SwResult::BadCell;

	const CellStruct cell { static_cast<short>(cellX), static_cast<short>(cellY) };
	if (!MapClass::Instance.CellExists(cell))
		return SwResult::BadCell;

	ReadState(pSuper, state);
	// No present check here: the warp half of a Chronosphere is never present,
	// and the engine's own Execute arm decides what a SpecialPlace may launch.

	// The 0x4C6B60 constructor writes Type, HouseIndex, Frame and the
	// SpecialPlace payload; IsExecuted is set for TargetEvent's reason.
	EventClass event(pPlayer->ArrayIndex, EventType::SpecialPlace, state->Index, cell);
	event.IsExecuted = false;

	if (!EventClass::OutList.Add(event))
	{
		Debug::Log("[HarnessOrders] OutList full; SpecialPlace sw=%d DROPPED\n", state->Index);
		return SwResult::QueueFull;
	}

	return SwResult::Ok;
}

SwResult HarnessOrders::State(const char* typeName, SuperState* state)
{
	HouseClass* pPlayer = nullptr;
	SuperClass* pSuper = nullptr;
	const SwResult r = ResolveSuper(typeName, &pPlayer, &pSuper);
	if (r != SwResult::Ok)
		return r;

	ReadState(pSuper, state);
	return SwResult::Ok;
}

const char* HarnessOrders::ResultReason(SwResult result)
{
	switch (result)
	{
	case SwResult::Ok:              return "ok";
	case SwResult::NotSinglePlayer: return "not-single-player";
	case SwResult::NoPlayerHouse:   return "no-player-house";
	case SwResult::UnknownType:     return "unknown-sw-type";
	case SwResult::BadCell:         return "bad-cell";
	case SwResult::QueueFull:       return "outlist-full";
	}
	return "unknown";
}

namespace
{
	TechnoTypeClass* FindTechnoType(const char* typeName)
	{
		TechnoTypeClass* pType = InfantryTypeClass::Find(typeName);
		if (!pType)
			pType = UnitTypeClass::Find(typeName);
		if (!pType)
			pType = BuildingTypeClass::Find(typeName);
		if (!pType)
			pType = AircraftTypeClass::Find(typeName);
		return pType;
	}

	AbstractType ObjectRtti(AbstractType typeRtti)
	{
		switch (typeRtti)
		{
		case AbstractType::BuildingType: return AbstractType::Building;
		case AbstractType::UnitType:     return AbstractType::Unit;
		case AbstractType::InfantryType: return AbstractType::Infantry;
		case AbstractType::AircraftType: return AbstractType::Aircraft;
		default:                         return typeRtti;
		}
	}

	ProdResult ResolveProduction(const char* typeName, HouseClass** outHouse, TechnoTypeClass** outType)
	{
		if (!IsSinglePlayer())
		{
			Debug::Log("[HarnessOrders] Refusing production verb: GameMode=%d is not SP\n",
				static_cast<int>(SessionClass::Instance.GameMode));
			return ProdResult::NotSinglePlayer;
		}

		HouseClass* pPlayer = HouseClass::CurrentPlayer;
		if (!pPlayer)
			return ProdResult::NoPlayerHouse;

		TechnoTypeClass* pType = FindTechnoType(typeName);
		if (!pType)
			return ProdResult::UnknownType;

		*outHouse = pPlayer;
		*outType = pType;
		return ProdResult::Ok;
	}
}

ProdResult HarnessOrders::Production(const char* typeName, EventType type)
{
	HouseClass* pPlayer = nullptr;
	TechnoTypeClass* pType = nullptr;
	const ProdResult r = ResolveProduction(typeName, &pPlayer, &pType);
	if (r != ProdResult::Ok)
		return r;

	EventClass event(pPlayer->ArrayIndex, type,
		static_cast<int>(pType->WhatAmI()), pType->GetArrayIndex(), static_cast<BOOL>(pType->Naval));
	event.IsExecuted = false;

	if (!EventClass::OutList.Add(event))
	{
		Debug::Log("[HarnessOrders] OutList full; production event type=%d DROPPED\n",
			static_cast<int>(type));
		return ProdResult::QueueFull;
	}

	return ProdResult::Ok;
}

ProdResult HarnessOrders::Place(const char* typeName, bool hasCell, int cellX, int cellY)
{
	HouseClass* pPlayer = nullptr;
	TechnoTypeClass* pType = nullptr;
	const ProdResult r = ResolveProduction(typeName, &pPlayer, &pType);
	if (r != ProdResult::Ok)
		return r;

	CellStruct cell { -1, -1 };
	if (hasCell)
	{
		if (cellX < 0 || cellY < 0)
			return ProdResult::BadCell;
		cell = CellStruct { static_cast<short>(cellX), static_cast<short>(cellY) };
		if (!MapClass::Instance.CellExists(cell))
			return ProdResult::BadCell;
	}

	EventClass event(pPlayer->ArrayIndex, EventType::Place, ObjectRtti(pType->WhatAmI()),
		hasCell ? pType->GetArrayIndex() : -1, static_cast<int>(pType->Naval), cell);
	event.IsExecuted = false;

	if (!EventClass::OutList.Add(event))
	{
		Debug::Log("[HarnessOrders] OutList full; place DROPPED\n");
		return ProdResult::QueueFull;
	}

	return ProdResult::Ok;
}

ProdResult HarnessOrders::Build(const char* typeName, BuildState* state)
{
	HouseClass* pPlayer = nullptr;
	TechnoTypeClass* pType = nullptr;
	const ProdResult r = ResolveProduction(typeName, &pPlayer, &pType);
	if (r != ProdResult::Ok)
		return r;

	for (int i = 0; i < FactoryClass::Array.Count; ++i)
	{
		FactoryClass* pFactory = FactoryClass::Array.GetItem(i);
		if (!pFactory || pFactory->Owner != pPlayer || !pFactory->Object)
			continue;
		if (pFactory->Object->GetTechnoType() != pType)
			continue;

		state->Progress = pFactory->Production.Value;
		state->OnHold = pFactory->OnHold;
		state->Suspended = pFactory->IsSuspended;
		state->Uid = pFactory->Object->UniqueID;
		return ProdResult::Ok;
	}

	return ProdResult::NoFactory;
}

const char* HarnessOrders::ResultReason(ProdResult result)
{
	switch (result)
	{
	case ProdResult::Ok:              return "ok";
	case ProdResult::NotSinglePlayer: return "not-single-player";
	case ProdResult::NoPlayerHouse:   return "no-player-house";
	case ProdResult::UnknownType:     return "unknown-type";
	case ProdResult::BadCell:         return "bad-cell";
	case ProdResult::QueueFull:       return "outlist-full";
	case ProdResult::NoFactory:       return "no-factory";
	}
	return "unknown";
}

OrderResult HarnessOrders::SellCell(int cellX, int cellY)
{
	if (!IsSinglePlayer())
		return OrderResult::NotSinglePlayer;

	HouseClass* pPlayer = HouseClass::CurrentPlayer;
	if (!pPlayer)
		return OrderResult::NoPlayerHouse;

	if (cellX < 0 || cellY < 0)
		return OrderResult::BadCell;
	const CellStruct cell { static_cast<short>(cellX), static_cast<short>(cellY) };
	if (!MapClass::Instance.CellExists(cell))
		return OrderResult::BadCell;

	EventClass event(pPlayer->ArrayIndex, EventType::SellCell, cell);
	event.IsExecuted = false;

	if (!EventClass::OutList.Add(event))
	{
		Debug::Log("[HarnessOrders] OutList full; sellcell DROPPED\n");
		return OrderResult::QueueFull;
	}

	return OrderResult::Ok;
}

namespace
{
	OrderResult QueueAreaGuard(HouseClass* pPlayer, TechnoClass* pTechno, const TargetClass& target)
	{
		const TargetClass src { static_cast<AbstractClass*>(pTechno) };
		const TargetClass none {};
		const EventClass event(pPlayer->ArrayIndex, src, Mission::Area_Guard, target, none, none);

		if (!EventClass::OutList.Add(event))
		{
			Debug::Log("[HarnessOrders] OutList full; area guard for uid=%u DROPPED\n", pTechno->UniqueID);
			return OrderResult::QueueFull;
		}

		return OrderResult::Ok;
	}
}

OrderResult HarnessOrders::GuardObject(unsigned int uid, unsigned int targetUid)
{
	if (!IsSinglePlayer())
		return OrderResult::NotSinglePlayer;

	HouseClass* pPlayer = HouseClass::CurrentPlayer;
	if (!pPlayer)
		return OrderResult::NoPlayerHouse;

	if (uid == targetUid)
		return OrderResult::SelfTarget;

	TechnoClass* pTechno = ResolveLive(uid);
	if (!pTechno)
		return OrderResult::AttackerExpired;

	TechnoClass* pTarget = ResolveLive(targetUid);
	if (!pTarget)
		return OrderResult::TargetExpired;

	const TargetClass target { static_cast<AbstractClass*>(pTarget) };
	return QueueAreaGuard(pPlayer, pTechno, target);
}

OrderResult HarnessOrders::GuardCell(unsigned int uid, int cellX, int cellY)
{
	if (!IsSinglePlayer())
		return OrderResult::NotSinglePlayer;

	if (cellX < 0 || cellY < 0)
		return OrderResult::BadCell;

	HouseClass* pPlayer = HouseClass::CurrentPlayer;
	if (!pPlayer)
		return OrderResult::NoPlayerHouse;

	TechnoClass* pTechno = ResolveLive(uid);
	if (!pTechno)
		return OrderResult::AttackerExpired;

	const CellStruct cell { static_cast<short>(cellX), static_cast<short>(cellY) };
	const TargetClass target { cell };
	return QueueAreaGuard(pPlayer, pTechno, target);
}

namespace
{
	OrderResult QueueMega(HouseClass* pPlayer, TechnoClass* pTechno, Mission mission,
		const TargetClass& target, const TargetClass& dest, bool planning, const char* what)
	{
		const TargetClass src { static_cast<AbstractClass*>(pTechno) };
		const TargetClass none {};
		EventClass event(pPlayer->ArrayIndex, src, mission, target, dest, none);
		event.IsExecuted = false;
		event.MegaMission.IsPlanningEvent = planning;

		if (!EventClass::OutList.Add(event))
		{
			Debug::Log("[HarnessOrders] OutList full; %s for uid=%u DROPPED\n", what, pTechno->UniqueID);
			return OrderResult::QueueFull;
		}

		return OrderResult::Ok;
	}

	OrderResult QueuePair(HouseClass* pPlayer, EventType type, const TargetClass& first, const TargetClass& second)
	{
		EventClass event(pPlayer->ArrayIndex, type, first, second);
		event.IsExecuted = false;
		if (!EventClass::OutList.Add(event))
		{
			Debug::Log("[HarnessOrders] OutList full; event type=%d DROPPED\n", static_cast<int>(type));
			return OrderResult::QueueFull;
		}

		return OrderResult::Ok;
	}

	OrderResult QueueSingle(HouseClass* pPlayer, EventType type, const TargetClass& target)
	{
		// The (house, type) constructor and the payload write 0x4C65E0 makes,
		// as TargetEvent does.
		EventClass event(pPlayer->ArrayIndex, type);
		event.IsExecuted = false;
		event.Idle.Whom = target;
		if (!EventClass::OutList.Add(event))
		{
			Debug::Log("[HarnessOrders] OutList full; event type=%d DROPPED\n", static_cast<int>(type));
			return OrderResult::QueueFull;
		}

		return OrderResult::Ok;
	}

	bool PlanningModeOn()
	{
		return *reinterpret_cast<const bool*>(0xAC4CF4);
	}

	// The PlanningMode key's press and release (0x00536750 passes CL = 0;
	// the sidebar button passes its own flag).
	void PlanningButtonPress()
	{
		reinterpret_cast<void(__fastcall*)(bool)>(0x731A50)(false);
	}

	void PlanningButtonRelease()
	{
		reinterpret_cast<void(__fastcall*)(bool)>(0x731A70)(false);
	}

	// The shared front of every verb below: single-player, a player house,
	// and the techno live when `uid` is not null.
	OrderResult Front(HouseClass** ppPlayer, const unsigned int* uid, TechnoClass** ppTechno)
	{
		if (!IsSinglePlayer())
			return OrderResult::NotSinglePlayer;

		*ppPlayer = HouseClass::CurrentPlayer;
		if (!*ppPlayer)
			return OrderResult::NoPlayerHouse;

		if (uid)
		{
			*ppTechno = ResolveLive(*uid);
			if (!*ppTechno)
				return OrderResult::AttackerExpired;
		}

		return OrderResult::Ok;
	}

	OrderResult CellTarget(int cellX, int cellY, TargetClass* out)
	{
		if (cellX < 0 || cellY < 0)
			return OrderResult::BadCell;

		const CellStruct cell { static_cast<short>(cellX), static_cast<short>(cellY) };
		*out = TargetClass { cell };
		return OrderResult::Ok;
	}

	OrderResult ObjectTarget(unsigned int uid, unsigned int targetUid, TargetClass* out)
	{
		if (uid == targetUid)
			return OrderResult::SelfTarget;

		TechnoClass* pTarget = ResolveLive(targetUid);
		if (!pTarget)
			return OrderResult::TargetExpired;

		*out = TargetClass { static_cast<AbstractClass*>(pTarget) };
		return OrderResult::Ok;
	}
}

OrderResult HarnessOrders::AttackMoveObject(unsigned int uid, unsigned int targetUid)
{
	HouseClass* pPlayer = nullptr;
	TechnoClass* pTechno = nullptr;
	OrderResult result = Front(&pPlayer, &uid, &pTechno);
	if (result != OrderResult::Ok)
		return result;

	TargetClass target {};
	result = ObjectTarget(uid, targetUid, &target);
	if (result != OrderResult::Ok)
		return result;

	if (!pTechno->CanAttackOnTheMove())
		return OrderResult::CannotAttackMove;

	return QueueMega(pPlayer, pTechno, Mission::AttackMove, target, TargetClass {},
		false, "attack-move");
}

OrderResult HarnessOrders::AttackMoveCell(unsigned int uid, int cellX, int cellY)
{
	HouseClass* pPlayer = nullptr;
	TechnoClass* pTechno = nullptr;
	OrderResult result = Front(&pPlayer, &uid, &pTechno);
	if (result != OrderResult::Ok)
		return result;

	TargetClass dest {};
	result = CellTarget(cellX, cellY, &dest);
	if (result != OrderResult::Ok)
		return result;

	if (!pTechno->CanAttackOnTheMove())
		return OrderResult::CannotAttackMove;

	return QueueMega(pPlayer, pTechno, Mission::AttackMove, TargetClass {}, dest,
		false, "attack-move");
}

OrderResult HarnessOrders::PlanCell(unsigned int uid, int cellX, int cellY)
{
	HouseClass* pPlayer = nullptr;
	TechnoClass* pTechno = nullptr;
	OrderResult result = Front(&pPlayer, &uid, &pTechno);
	if (result != OrderResult::Ok)
		return result;

	TargetClass dest {};
	result = CellTarget(cellX, cellY, &dest);
	if (result != OrderResult::Ok)
		return result;

	if (!PlanningModeOn())
		PlanningButtonPress();

	return QueueMega(pPlayer, pTechno, Mission::Move, TargetClass {}, dest,
		true, "plan");
}

OrderResult HarnessOrders::PlanObject(unsigned int uid, unsigned int targetUid)
{
	HouseClass* pPlayer = nullptr;
	TechnoClass* pTechno = nullptr;
	OrderResult result = Front(&pPlayer, &uid, &pTechno);
	if (result != OrderResult::Ok)
		return result;

	TargetClass target {};
	result = ObjectTarget(uid, targetUid, &target);
	if (result != OrderResult::Ok)
		return result;

	if (!PlanningModeOn())
		PlanningButtonPress();

	return QueueMega(pPlayer, pTechno, Mission::Attack, target, TargetClass {},
		true, "plan");
}

OrderResult HarnessOrders::PlanConnectCell(unsigned int uid, int cellX, int cellY)
{
	HouseClass* pPlayer = nullptr;
	TechnoClass* pTechno = nullptr;
	OrderResult result = Front(&pPlayer, &uid, &pTechno);
	if (result != OrderResult::Ok)
		return result;

	TargetClass node {};
	result = CellTarget(cellX, cellY, &node);
	if (result != OrderResult::Ok)
		return result;

	return QueuePair(pPlayer, EventType::PlanConnect, TargetClass { static_cast<AbstractClass*>(pTechno) }, node);
}

OrderResult HarnessOrders::PlanConnectObject(unsigned int uid, unsigned int targetUid)
{
	HouseClass* pPlayer = nullptr;
	TechnoClass* pTechno = nullptr;
	OrderResult result = Front(&pPlayer, &uid, &pTechno);
	if (result != OrderResult::Ok)
		return result;

	TargetClass node {};
	result = ObjectTarget(uid, targetUid, &node);
	if (result != OrderResult::Ok)
		return result;

	return QueuePair(pPlayer, EventType::PlanConnect, TargetClass { static_cast<AbstractClass*>(pTechno) }, node);
}

OrderResult HarnessOrders::PlanDeleteCell(int cellX, int cellY)
{
	HouseClass* pPlayer = nullptr;
	OrderResult result = Front(&pPlayer, nullptr, nullptr);
	if (result != OrderResult::Ok)
		return result;

	TargetClass node {};
	result = CellTarget(cellX, cellY, &node);
	if (result != OrderResult::Ok)
		return result;

	return QueueSingle(pPlayer, EventType::PlanNodeDelete, node);
}

OrderResult HarnessOrders::PlanDeleteObject(unsigned int targetUid)
{
	HouseClass* pPlayer = nullptr;
	OrderResult result = Front(&pPlayer, nullptr, nullptr);
	if (result != OrderResult::Ok)
		return result;

	TechnoClass* pTarget = ResolveLive(targetUid);
	if (!pTarget)
		return OrderResult::TargetExpired;

	const TargetClass node { static_cast<AbstractClass*>(pTarget) };

	return QueueSingle(pPlayer, EventType::PlanNodeDelete, node);
}

OrderResult HarnessOrders::PlanCommit()
{
	HouseClass* pPlayer = nullptr;
	OrderResult result = Front(&pPlayer, nullptr, nullptr);
	if (result != OrderResult::Ok)
		return result;

	if (!PlanningModeOn())
		return OrderResult::NotPlanning;

	PlanningButtonRelease();
	return OrderResult::Ok;
}

OrderResult HarnessOrders::Select(const unsigned int* uids, int count, int* selected)
{
	*selected = 0;

	HouseClass* pPlayer = nullptr;
	OrderResult result = Front(&pPlayer, nullptr, nullptr);
	if (result != OrderResult::Ok)
		return result;

	if (count < 1 || count > MaxSelect)
		return OrderResult::BadSelectList;

	TechnoClass* technos[MaxSelect];
	for (int i = 0; i < count; ++i)
	{
		for (int j = 0; j < i; ++j)
		{
			if (uids[j] == uids[i])
				return OrderResult::BadSelectList;
		}

		TechnoClass* pTechno = ResolveLive(uids[i]);
		if (!pTechno)
			return OrderResult::NoObject;
		if (pTechno->Owner != pPlayer)
			return OrderResult::NotLocal;
		if (!pTechno->CanBeSelected())
			return OrderResult::NotSelectable;

		technos[i] = pTechno;
	}

	MapClass::UnselectAll();
	for (int i = 0; i < count; ++i)
	{
		if (technos[i]->Select())
			++*selected;
	}

	return OrderResult::Ok;
}

namespace
{
	OrderResult TeamFront(int team)
	{
		HouseClass* pPlayer = nullptr;
		const OrderResult result = Front(&pPlayer, nullptr, nullptr);
		if (result != OrderResult::Ok)
			return result;

		if (team < 1 || team > 10)
			return OrderResult::BadTeam;

		return OrderResult::Ok;
	}

	OrderResult RunTeamCommand(int team, unsigned int body)
	{
		const OrderResult result = TeamFront(team);
		if (result != OrderResult::Ok)
			return result;

		reinterpret_cast<void(__fastcall*)(int)>(body)(team);
		return OrderResult::Ok;
	}
}

OrderResult HarnessOrders::TeamCreate(int team)
{
	return RunTeamCommand(team, 0x731060);
}

OrderResult HarnessOrders::TeamSelect(int team)
{
	return RunTeamCommand(team, 0x7311C0);
}

OrderResult HarnessOrders::TeamAdd(int team)
{
	return RunTeamCommand(team, 0x7314C0);
}

OrderResult HarnessOrders::Guard(unsigned int uid)
{
	if (!IsSinglePlayer())
		return OrderResult::NotSinglePlayer;

	HouseClass* pPlayer = HouseClass::CurrentPlayer;
	if (!pPlayer)
		return OrderResult::NoPlayerHouse;

	TechnoClass* pTechno = ResolveLive(uid);
	if (!pTechno)
		return OrderResult::TargetExpired;

	const TargetClass src { static_cast<AbstractClass*>(pTechno) };
	const TargetClass none {};
	const EventClass event(pPlayer->ArrayIndex, src, Mission::Guard, none, none, none);

	if (!EventClass::OutList.Add(event))
	{
		Debug::Log("[HarnessOrders] OutList full; guard for uid=%u DROPPED\n", uid);
		return OrderResult::QueueFull;
	}

	return OrderResult::Ok;
}
