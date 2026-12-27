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

#include "HarnessProbe.h"
#include "HarnessManifest.h"
#include "HarnessOrders.h"
#include "HarnessSnapshot.h"
#include "CellDump.h"
#include "SyncDump.h"

#include <Helpers/Macro.h>
#include <Utilities/Debug.h>

#include <ScenarioClass.h>
// FootClass.h, not TechnoClass.h: the latter instantiates the generic_cast
// helpers in YRpp/Helpers/Cast.h, which static_assert on a COMPLETE FootClass.
// Including TechnoClass.h alone fails to compile. This is the same include the
// other TechnoClass consumers use (src/Misc/Bugfixes.OpenTopCloak.cpp).
#include <FootClass.h>
#include <Unsorted.h>
#include <EventClass.h>
#include <HouseClass.h>
#include <MapClass.h>
#include <TacticalClass.h>
#include <Surface.h>

#include <Windows.h>
#include <intrin.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>

bool HarnessProbe::Enable = false;
bool HarnessProbe::QuitOnEnd = false;
char HarnessProbe::Dir[HarnessProbe::MaxDirLen] = "HARNESS";
int HarnessProbe::PinnedSeed = 0;

namespace
{
	// ---------------------------------------------------------------------
	// Raw engine addresses that YRpp does not name.
	//
	// The four bytes MainLoop tests at 0x55DE4F..0x55DE71. When any is set the
	// frame counter is NOT incremented (the jump to 0x55DEC8 skips it) - but our
	// hook at 0x55DDA0 has already run.
	//
	// These were originally described as "modal dialog up" gates. That was wrong.
	// They are GAME-OVER flags, cleared together at scenario start
	// (0x52DA78..0x52DA8D) and forming the outer game loop's termination test at
	// 0x55D059:
	//     0xA83D48  EXIT event processed   (0x4C7917, right after the string
	//                                       "Processing EXIT event on frame %d")
	//     0xA83D49  player won             (HouseClass::vf_23 @0x4F8440)
	//     0xA8ECD0  player defeated        (same)
	//     0x8B41C0  quit/abort chosen      (0x48CB2E, in ShowSpecialDialog)
	//
	// So the no-frame-advance path is the TERMINAL frame of a match, not a dialog.
	// And it is not observable from here: the EXIT event executes at 0x55DE40,
	// AFTER this hook, and the outer loop at 0x48CE8F then exits - so MainLoop is
	// never entered again with a flag set. Measured no_advance == 0 across 23,658
	// records. They are still recorded because a nonzero reading would falsify
	// that chain, which is worth knowing cheaply.
	// ---------------------------------------------------------------------
	inline unsigned char OverFlagExit()     { return *reinterpret_cast<const unsigned char*>(0xA83D48); }
	inline unsigned char OverFlagWon()      { return *reinterpret_cast<const unsigned char*>(0xA83D49); }
	inline unsigned char OverFlagDefeated() { return *reinterpret_cast<const unsigned char*>(0xA8ECD0); }
	inline unsigned char OverFlagAbort()    { return *reinterpret_cast<const unsigned char*>(0x8B41C0); }

	// The single-target EventClass verbs (HarnessOrders::TargetEvent). One
	// row per verb: its EventType, the ack token on a successful queue, and
	// the rejection token when `uid` is missing. `power` is listed under
	// PowerOn and switches to PowerOff on `state=off` at the call site.
	struct TargetVerb
	{
		const char* Name;
		EventType Type;
		const char* Queued;
		const char* MissingArgs;
	};

	const TargetVerb targetVerbs[] =
	{
		{ "sell",    EventType::Sell,    "sell-queued",    "missing-sell-args"    },
		{ "power",   EventType::PowerOn, "power-queued",   "missing-power-args"   },
		{ "deploy",  EventType::Deploy,  "deploy-queued",  "missing-deploy-args"  },
		{ "idle",    EventType::Idle,    "idle-queued",    "missing-idle-args"    },
		{ "scatter", EventType::Scatter, "scatter-queued", "missing-scatter-args" },
		{ "repair",  EventType::Repair,  "repair-queued",  "missing-repair-args"  },
		{ "primary", EventType::Primary, "primary-queued",   "missing-primary-args" },
	};

	const TargetVerb* FindTargetVerb(const char* verb)
	{
		for (const TargetVerb& tv : targetVerbs)
		{
			if (std::strcmp(verb, tv.Name) == 0)
				return &tv;
		}
		return nullptr;
	}

	// One buffered observation. Written every invocation, flushed in batches so
	// we never do file IO on most render calls.
	struct ObsRecord
	{
		int Session;
		int Frame;
		int PauseCount;      // Scenario->unknown_62C, the pause nesting counter
		unsigned int Tick;   // GetTickCount(), to expose wall-clock gaps
		unsigned int Esp;    // stack depth - THE re-entrancy signal, see below
		unsigned char IsPaused;
		unsigned char Flags; // bit0..bit3 = game-over flags exit/won/defeated/abort
	};

	ObsRecord obsBuf[HarnessProbe::MaxObsRecords];
	int obsCount = 0;

	// --- Per-session state. Reset by ResetSession() at a detected game boundary.
	//
	// sessionId is MINTED (GetTickCount), never read from the engine - see the
	// session-identity note in HarnessProbe.h for why borrowing UniqueID was
	// wrong and what it cost.
	int sessionId = 0;
	bool sessionOpen = false;
	int lastFrame = -1;

	// --- Per-PROCESS state. Deliberately NOT reset on a new session.
	//
	// Rewinding the command scanner is what let the old build rescan a stale
	// inbox and emit 978 terminal acks for 7 commands. The id namespace is flat
	// across the whole process run; the controller resumes from next_command in
	// status.txt, so it never needs the counter to rewind.
	int nextCommandId = 1;

	// Last non-sentinel Scenario->UniqueID, for boundary detection only.
	int lastUniqueId = -1;
	unsigned int lastObsFlushTick = 0;
	unsigned int lastStatusTick = 0;
	int lastObsFlushFrame = 0;
	int lastStatusFrame = 0;
	int hookInvocations = 0;
	int framesAdvanced = 0;
	int noAdvanceInvocations = 0;
	int waitingSinceFrame = 0;
	int lastConsumedId = 0;                 // see DuplicateWatch below
	FILETIME lastConsumedWrite = { 0, 0 };
	bool ended = false;
	// Set by the `end` verb under HARNESS.QuitOnEnd; serviced one hook
	// invocation later so the end frame lands in the archive first.
	bool quitPending = false;
	bool dirsCreated = false;

	// Error/visibility counters. These are surfaced in status.txt rather than
	// only in the engine debug log, so the evidence bundle the human hands back
	// can never look clean while silently missing records.
	int obsDropped = 0;
	int flushFailures = 0;
	int ackWriteFailures = 0;
	int statusWriteFailures = 0;
	int duplicatesSuppressed = 0;
	int consumeFailures = 0;   // .cmd -> .done rename failed; rescan hazard re-armed

	// Exactly-once bookkeeping: bit i set once command id (i+1) reached a
	// terminal ack. Fixed storage, never grows.
	unsigned char seenMask[(HarnessProbe::MaxCommands + 7) / 8];

	inline bool WasSeen(int id)
	{
		if (id < 1 || id > HarnessProbe::MaxCommands)
			return true; // out of range ids are treated as already handled
		const int i = id - 1;
		return (seenMask[i >> 3] & (1u << (i & 7))) != 0;
	}

	inline void MarkSeen(int id)
	{
		if (id < 1 || id > HarnessProbe::MaxCommands)
			return;
		const int i = id - 1;
		seenMask[i >> 3] = static_cast<unsigned char>(seenMask[i >> 3] | (1u << (i & 7)));
	}

	inline void ClearSeen(int id)
	{
		if (id < 1 || id > HarnessProbe::MaxCommands)
			return;
		const int i = id - 1;
		seenMask[i >> 3] = static_cast<unsigned char>(seenMask[i >> 3] & ~(1u << (i & 7)));
	}

	void EnsureDirs()
	{
		if (dirsCreated)
			return;
		dirsCreated = true;

		char path[MAX_PATH];
		CreateDirectoryA(HarnessProbe::Dir, nullptr);
		std::snprintf(path, sizeof(path), "%s\\inbox", HarnessProbe::Dir);
		CreateDirectoryA(path, nullptr);
	}

	void FlushObs()
	{
		if (obsCount <= 0)
			return;

		char path[MAX_PATH];
		std::snprintf(path, sizeof(path), "%s\\frames.txt", HarnessProbe::Dir);

		FILE* pFile = std::fopen(path, "at");
		if (!pFile)
		{
			++flushFailures;
			obsDropped += obsCount;
			Debug::Log("[HarnessProbe] Could not append to %s; dropped %d observation(s)\n",
				path, obsCount);
			obsCount = 0;
			return;
		}

		for (int i = 0; i < obsCount; ++i)
		{
			const ObsRecord& r = obsBuf[i];
			std::fprintf(pFile,
				"S=%d F=%d tick=%u pause=%d paused=%d flags=%02X esp=%08X\n",
				r.Session, r.Frame, r.Tick, r.PauseCount,
				static_cast<int>(r.IsPaused),
				static_cast<unsigned int>(r.Flags), r.Esp);
		}

		std::fclose(pFile);
		obsCount = 0;
	}

	void WriteStatus(int frame)
	{
		// Rewritten (not appended) so the controller can read a small file and
		// detect a stalled or exited engine by a frozen tick.
		char tmp[MAX_PATH];
		char path[MAX_PATH];
		std::snprintf(tmp, sizeof(tmp), "%s\\status.tmp", HarnessProbe::Dir);
		std::snprintf(path, sizeof(path), "%s\\status.txt", HarnessProbe::Dir);

		FILE* pFile = std::fopen(tmp, "wt");
		if (!pFile)
		{
			++statusWriteFailures;
			return;
		}

		std::fprintf(pFile,
			"session=%d\nframe=%d\ntick=%u\ninvocations=%d\nframes_advanced=%d\n"
			"no_advance=%d\nnext_command=%d\nwaiting_since_frame=%d\nended=%d\n"
			"obs_dropped=%d\nflush_failures=%d\nack_write_failures=%d\n"
			"status_write_failures=%d\nduplicates_suppressed=%d\n"
			"consume_failures=%d\n",
			sessionId, frame, static_cast<unsigned int>(GetTickCount()),
			hookInvocations, framesAdvanced, noAdvanceInvocations,
			nextCommandId, waitingSinceFrame, ended ? 1 : 0,
			obsDropped, flushFailures, ackWriteFailures,
			statusWriteFailures, duplicatesSuppressed, consumeFailures);
		std::fclose(pFile);

		// Atomic publication, same discipline we require of the controller. A
		// reader holding status.txt open without FILE_SHARE_DELETE makes this
		// fail; retry once, then count it so a frozen heartbeat is explainable.
		if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
		{
			if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
				++statusWriteFailures;
		}
	}

	// What one `screenshot` verb learned about the engine's own surface. Every
	// field is READ BACK from the surface the pixels came from, never from the
	// ini that requested it -- RA2MD.ini's ScreenWidth is a request and the
	// engine is free to clamp it, so a capture campaign sized off the ini and
	// not off this is sized off a number nothing confirmed.
	struct ShotInfo
	{
		int Width;
		int Height;
		int Bpp;
		int Stride;
		int ViewX, ViewY, ViewW, ViewH;
		int TacX, TacY;
	};

	// Dump DSurface::Composite to <Dir>\shots\<session>-<frame>-<id>.rsh.
	//
	// The file is a one-line ASCII header then rows of raw pixels, row-compacted
	// to Width*Bpp so the reader never has to know the surface's padding.
	bool WriteShot(int sessionId, int frame, int id, ShotInfo& out)
	{
		std::memset(&out, 0, sizeof(out));

		DSurface* pSurface = DSurface::Composite;
		if (!pSurface)
			return false;

		out.Width = pSurface->GetWidth();
		out.Height = pSurface->GetHeight();
		out.Bpp = pSurface->GetBytesPerPixel();
		out.ViewX = DSurface::ViewBounds.X;
		out.ViewY = DSurface::ViewBounds.Y;
		out.ViewW = DSurface::ViewBounds.Width;
		out.ViewH = DSurface::ViewBounds.Height;

		if (TacticalClass::Instance)
		{
			out.TacX = TacticalClass::Instance->TacticalPos.X;
			out.TacY = TacticalClass::Instance->TacticalPos.Y;
		}

		if (out.Width <= 0 || out.Height <= 0 || out.Bpp <= 0)
			return false;

		char dirPath[MAX_PATH];
		std::snprintf(dirPath, sizeof(dirPath), "%s\\shots", HarnessProbe::Dir);
		CreateDirectoryA(dirPath, nullptr);

		auto* pBits = static_cast<const unsigned char*>(pSurface->Lock(0, 0));
		if (!pBits)
			return false;

		// GetPitch is documented as bytes per scanline, but the engine's own
		// surfaces report the PADDING on some paths. Both conventions are
		// accepted by the only rule that separates them, and the branch taken is
		// written into the header so the reader is never guessing.
		const int pitch = pSurface->GetPitch();
		const int rowBytes = out.Width * out.Bpp;
		out.Stride = (pitch >= rowBytes) ? pitch : (rowBytes + pitch);

		char path[MAX_PATH];
		std::snprintf(path, sizeof(path), "%s\\%d-%d-%d.rsh", dirPath, sessionId, frame, id);

		FILE* pFile = std::fopen(path, "wb");
		if (!pFile)
		{
			pSurface->Unlock();
			return false;
		}

		std::fprintf(pFile,
			"RSHOT1 w=%d h=%d bpp=%d stride=%d pitch=%d view=%d,%d,%d,%d tac=%d,%d frame=%d session=%d\n",
			out.Width, out.Height, out.Bpp, out.Stride, pitch,
			out.ViewX, out.ViewY, out.ViewW, out.ViewH,
			out.TacX, out.TacY, frame, sessionId);

		bool ok = true;
		for (int y = 0; y < out.Height && ok; ++y)
			ok = std::fwrite(pBits + static_cast<size_t>(y) * out.Stride, 1, rowBytes, pFile)
				== static_cast<size_t>(rowBytes);

		std::fclose(pFile);
		pSurface->Unlock();
		return ok;
	}

	// Returns false when the ack could not be written. The caller MUST then
	// leave the command unconsumed and retry, otherwise the controller waits
	// forever for a terminal ack that will never appear.
	bool WriteAck(int id, const char* status, const char* reason,
		int requestedFrame, int actualFrame)
	{
		char path[MAX_PATH];
		std::snprintf(path, sizeof(path), "%s\\acks.txt", HarnessProbe::Dir);

		FILE* pFile = std::fopen(path, "at");
		if (!pFile)
		{
			++ackWriteFailures;
			Debug::Log("[HarnessProbe] Could not append ack for id=%d to %s\n", id, path);
			return false;
		}

		// reason must never contain a space - the controller parses this line
		// as whitespace-separated KEY=value tokens.
		std::fprintf(pFile,
			"id=%d status=%s reason=%s requested_frame=%d actual_frame=%d session=%d\n",
			id, status, reason, requestedFrame, actualFrame, sessionId);
		std::fclose(pFile);
		return true;
	}

	// Pull one KEY=value line's value out of a NUL-terminated buffer. Matches
	// only at a line start, so `id` never matches `idx=`. Tolerates CRLF, a
	// missing trailing newline, and whitespace around the value.
	bool ReadKey(const char* body, const char* key, char* out, int outSize)
	{
		const int keyLen = static_cast<int>(std::strlen(key));
		const char* p = body;

		while (*p)
		{
			if (std::strncmp(p, key, keyLen) == 0 && p[keyLen] == '=')
			{
				const char* v = p + keyLen + 1;
				while (*v == ' ' || *v == '\t')
					++v;

				int n = 0;
				while (v[n] && v[n] != '\r' && v[n] != '\n' && n < outSize - 1)
				{
					out[n] = v[n];
					++n;
				}
				while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t'))
					--n;
				out[n] = '\0';
				return true;
			}

			while (*p && *p != '\n')
				++p;
			if (*p == '\n')
				++p;
		}

		return false;
	}

	// Watch the most recently consumed command for REPUBLICATION.
	//
	// The scanner is strictly in-order and never re-opens a consumed file, so
	// exactly-once actually rests on nextCommandId monotonicity and the seenMask
	// path is otherwise unreachable - which would make any "duplicate
	// suppressed" claim vacuous. This watch is what makes it non-vacuous.
	//
	// Since a consumed command is renamed .cmd -> .done, the .cmd path normally
	// stops existing and this returns early. If it REAPPEARS, the controller has
	// republished that id - a genuine duplicate we are declining to re-execute.
	// (Before the rename existed, the file stayed on disk and mere existence
	// proved nothing, so the test was against the last-write time instead; that
	// comparison is kept, and now also covers a republish that lands on top of a
	// rename that failed.)
	bool GetWriteTime(const char* path, FILETIME& out)
	{
		WIN32_FILE_ATTRIBUTE_DATA data;
		if (!GetFileAttributesExA(path, GetFileExInfoStandard, &data))
			return false;
		out = data.ftLastWriteTime;
		return true;
	}

	void DuplicateWatch()
	{
		if (lastConsumedId == 0)
			return;

		char path[MAX_PATH];
		std::snprintf(path, sizeof(path), "%s\\inbox\\%06d.cmd",
			HarnessProbe::Dir, lastConsumedId);

		FILETIME now;
		if (!GetWriteTime(path, now))
			return;

		if (now.dwLowDateTime != lastConsumedWrite.dwLowDateTime ||
			now.dwHighDateTime != lastConsumedWrite.dwHighDateTime)
		{
			lastConsumedWrite = now;
			++duplicatesSuppressed;
			Debug::Log("[HarnessProbe] id=%d republished and suppressed (exactly-once)\n",
				lastConsumedId);
		}
	}

	// Try to consume command `id`. Returns true when a file was found and
	// reached a terminal ack (so the scanner may advance), false when the file
	// is not there yet, is not yet due, or its ack could not be written.
	bool TryConsumeCommand(int id, int frame)
	{
		char path[MAX_PATH];
		char donePath[MAX_PATH];
		std::snprintf(path, sizeof(path), "%s\\inbox\\%06d.cmd", HarnessProbe::Dir, id);
		std::snprintf(donePath, sizeof(donePath), "%s\\inbox\\%06d.done", HarnessProbe::Dir, id);

		FILE* pFile = std::fopen(path, "rb");
		if (!pFile)
		{
			// No .cmd. If a .done is sitting there, this id was already consumed
			// in an earlier run of this process - advance past it silently rather
			// than stalling the scanner. Without this the scanner would block
			// forever on a gap, since consumed files no longer answer to .cmd.
			if (GetFileAttributesA(donePath) != INVALID_FILE_ATTRIBUTES)
				return true;
			return false;
		}

		// The file exists. Because the controller publishes by rename, an
		// openable file is complete - we never see a partial write.
		// Request one byte more than the cap so an exactly-cap-sized file is
		// accepted and only a genuinely larger one is rejected.
		char body[HarnessProbe::MaxCmdFileBytes + 2];
		const size_t n = std::fread(body, 1, HarnessProbe::MaxCmdFileBytes + 1, pFile);
		std::fclose(pFile);
		body[n] = '\0';

		if (WasSeen(id))
		{
			++duplicatesSuppressed;

			// CONSUME THE DUPLICATE TOO. Returning here without the rename used
			// to leave a republished .cmd on disk indefinitely. seenMask made
			// that harmless within the process -- but it is per-process, so the
			// NEXT game process starts with an empty mask, walks the inbox from
			// id 1 again, finds the survivor, and emits a second terminal ack
			// for an id that already had one. Measured 2026-07-21: id=1 picked
			// up an `executed` in one game and a `stale-session` in the next.
			//
			// Only the session check stopped that being a re-EXECUTION. A
			// duplicate carrying the current session id would have re-run.
			if (!MoveFileExA(path, donePath, MOVEFILE_REPLACE_EXISTING))
			{
				++consumeFailures;
				Debug::Log("[HarnessProbe] Could not rename duplicate %s -> .done (id=%d)\n",
					path, id);
			}
			return true;
		}
		MarkSeen(id);

		// Every path below either writes exactly one terminal ack, or clears
		// the seen bit and returns false so the command is retried.
		bool acked = true;

		if (n > static_cast<size_t>(HarnessProbe::MaxCmdFileBytes))
		{
			acked = WriteAck(id, "rejected", "oversize", 0, frame);
		}
		else
		{
			char buf[64];

			// --- Stale-session rejection. The restart guard: a command staged
			// for a previous run carries the previous nonce and must never
			// execute against the new game.
			if (!ReadKey(body, "session", buf, sizeof(buf)))
			{
				acked = WriteAck(id, "rejected", "missing-session", 0, frame);
			}
			else if (std::atoi(buf) != sessionId)
			{
				acked = WriteAck(id, "rejected", "stale-session", 0, frame);
			}
			else if (!ReadKey(body, "id", buf, sizeof(buf)) || std::atoi(buf) != id)
			{
				// Id must agree with the filename or ordering is meaningless.
				acked = WriteAck(id, "rejected", "id-mismatch", 0, frame);
			}
			else
			{
				int requestedFrame = 0;
				char frameBuf[64];
				if (ReadKey(body, "frame", frameBuf, sizeof(frameBuf)))
					requestedFrame = std::atoi(frameBuf);

				if (!ReadKey(body, "verb", buf, sizeof(buf)))
				{
					acked = WriteAck(id, "rejected", "missing-verb", requestedFrame, frame);
				}
				else if (requestedFrame > 0 && frame > requestedFrame)
				{
					// Late detection. In single-player the engine has no "too
					// late" abort (Execute_DoList only aborts late events when
					// GameMode is not Campaign/Skirmish), so the harness must
					// enforce this itself.
					acked = WriteAck(id, "rejected", "late", requestedFrame, frame);
				}
				else if (requestedFrame > 0 && frame < requestedFrame)
				{
					// Not yet due: defer, and let the scanner retry.
					ClearSeen(id);
					if (waitingSinceFrame == 0)
						waitingSinceFrame = frame;
					return false;
				}
				// --- Execute. Every verb is read-only by construction; this
				// probe never mutates game state or queues events.
				else if (std::strcmp(buf, "noop") == 0)
				{
					acked = WriteAck(id, "executed", "noop", requestedFrame, frame);
				}
				else if (std::strcmp(buf, "count-technos") == 0)
				{
					char reason[64];
					std::snprintf(reason, sizeof(reason), "technos=%d", TechnoClass::Array.Count);
					acked = WriteAck(id, "executed", reason, requestedFrame, frame);
				}
				else if (std::strcmp(buf, "snapshot") == 0)
				{
					if (HarnessSnapshot::Write(HarnessProbe::Dir, sessionId, frame, id))
						acked = WriteAck(id, "executed", "snapshot-written", requestedFrame, frame);
					else
						acked = WriteAck(id, "failed", "snapshot-write-failed", requestedFrame, frame);
				}
				else if (std::strcmp(buf, "dump-cells") == 0)
				{
					// Schedule STRICTLY ahead, never the current frame: four
					// Syringe tenants share 0x55DDA0 and chain order is not ours
					// to control, so CellDump::PerFrame may already have run this
					// invocation. frame+1 is order-independent.
					const int target = frame + 1;
					if (!CellDump::Enable)
					{
						// An "executed" ack here would claim a dump exists even
						// though CellDump is disarmed (no CELLDUMP.Frames set in
						// RA2MD.ini) and PerFrame() bails before writing anything -
						// a lying ack is worse than a rejection, so catch this
						// before the schedule or capacity guard are touched at all.
						acked = WriteAck(id, "rejected", "celldump-disabled", requestedFrame, frame);
					}
					else if (CellDump::FrameCount >= CellDump::MaxDumpFrames)
					{
						acked = WriteAck(id, "rejected", "celldump-full", requestedFrame, frame);
					}
					else
					{
						CellDump::Frames[CellDump::FrameCount++] = target;
						char reason[64];
						std::snprintf(reason, sizeof(reason), "celldump-at=%d", target);
						acked = WriteAck(id, "executed", reason, requestedFrame, frame);
					}
				}
				else if (std::strcmp(buf, "move") == 0)
				{
					// The only state-mutating verb. Every non-Ok outcome is a
					// terminal `rejected`, not `failed`: each one means "the
					// harness declined to act, and here is exactly why".
					// `failed` stays reserved for our own machinery breaking,
					// the way snapshot-write-failed does.
					char argBuf[64];

					unsigned int uid = 0;
					int cellX = -1;
					int cellY = -1;
					bool argsOk = true;

					if (ReadKey(body, "uid", argBuf, sizeof(argBuf)))
						uid = static_cast<unsigned int>(std::strtoul(argBuf, nullptr, 10));
					else
						argsOk = false;

					if (ReadKey(body, "x", argBuf, sizeof(argBuf)))
						cellX = std::atoi(argBuf);
					else
						argsOk = false;

					if (ReadKey(body, "y", argBuf, sizeof(argBuf)))
						cellY = std::atoi(argBuf);
					else
						argsOk = false;

					if (!argsOk)
					{
						acked = WriteAck(id, "rejected", "missing-move-args",
							requestedFrame, frame);
					}
					else
					{
						const OrderResult result = HarnessOrders::Move(uid, cellX, cellY);
						acked = WriteAck(id,
							result == OrderResult::Ok ? "executed" : "rejected",
							HarnessOrders::ResultReason(result), requestedFrame, frame);
					}
				}
				else if (std::strcmp(buf, "spawn") == 0)
				{
					// The second state-mutating verb, gated identically to
					// move (single-player only - HarnessOrders.h). Every
					// non-Ok outcome is a terminal `rejected`, matching
					// move's convention: "the harness declined to act, and
					// here is exactly why", never a crash and never a
					// silent no-op that leaks the allocated object.
					char typeBuf[64];
					char argBuf[64];
					int cellX = -1;
					int cellY = -1;
					bool argsOk = true;

					if (!ReadKey(body, "type", typeBuf, sizeof(typeBuf)))
						argsOk = false;

					if (ReadKey(body, "x", argBuf, sizeof(argBuf)))
						cellX = std::atoi(argBuf);
					else
						argsOk = false;

					if (ReadKey(body, "y", argBuf, sizeof(argBuf)))
						cellY = std::atoi(argBuf);
					else
						argsOk = false;

					if (!argsOk)
					{
						acked = WriteAck(id, "rejected", "missing-spawn-args",
							requestedFrame, frame);
					}
					else
					{
						unsigned int uid = 0;
						const SpawnResult result = HarnessOrders::Spawn(typeBuf, cellX, cellY, &uid);
						if (result == SpawnResult::Ok)
						{
							// The label-to-UID binding: the harness's own
							// AbstractClass::UniqueID, never an array index
							// (HarnessOrders.h) - embedded here so the host
							// can bind whatever label it staged this command
							// under to the real, stable identity.
							char reason[64];
							std::snprintf(reason, sizeof(reason), "spawned-uid=%u", uid);
							acked = WriteAck(id, "executed", reason, requestedFrame, frame);
						}
						else
						{
							acked = WriteAck(id, "rejected",
								HarnessOrders::ResultReason(result), requestedFrame, frame);
						}
					}
				}
				else if (std::strcmp(buf, "attack") == 0 || std::strcmp(buf, "capture") == 0 || std::strcmp(buf, "enter") == 0
					|| std::strcmp(buf, "grind") == 0)
				{
					// `capture` shares every line but the Mission (Capture, its
					// object in dest) and the ack, `capture-queued`.
					const bool capture = buf[0] == 'c';
					const bool enter = buf[0] == 'e';
					const bool grind = buf[0] == 'g';
					// The third state-mutating verb, gated identically to move
					// and spawn (single-player only - HarnessOrders.h). Same
					// convention: every non-Ok outcome is a terminal
					// `rejected`, never `failed`.
					//
					// The `executed` status here means the HARNESS executed the
					// verb - it queued a MegaMission - exactly as it does for
					// move. It does NOT mean the attacker fired. The reason
					// token says which: `attack-queued`. AttackReason, not
					// ResultReason, because the two verbs share OrderResult and
					// differ on Ok, where ResultReason would say `move-queued`.
					char argBuf[64];

					unsigned int uid = 0;
					unsigned int targetUid = 0;
					int cellX = -1;
					int cellY = -1;
					bool atCell = false;
					bool argsOk = true;

					if (ReadKey(body, "uid", argBuf, sizeof(argBuf)))
						uid = static_cast<unsigned int>(std::strtoul(argBuf, nullptr, 10));
					else
						argsOk = false;

					if (ReadKey(body, "target", argBuf, sizeof(argBuf)))
						targetUid = static_cast<unsigned int>(std::strtoul(argBuf, nullptr, 10));
					else if (!capture && !enter && !grind && ReadKey(body, "x", argBuf, sizeof(argBuf)))
					{
						// `attack uid=.. x=.. y=..` is force-fire at the ground.
						atCell = true;
						cellX = std::atoi(argBuf);
						if (ReadKey(body, "y", argBuf, sizeof(argBuf)))
							cellY = std::atoi(argBuf);
						else
							argsOk = false;
					}
					else
						argsOk = false;

					if (!argsOk)
					{
						acked = WriteAck(id, "rejected",
							capture ? "missing-capture-args" : enter ? "missing-enter-args"
								: grind ? "missing-grind-args" : "missing-attack-args",
							requestedFrame, frame);
					}
					else
					{
						const OrderResult result = capture
							? HarnessOrders::Capture(uid, targetUid)
							: enter ? HarnessOrders::Enter(uid, targetUid)
							: grind ? HarnessOrders::Grind(uid, targetUid)
							: atCell ? HarnessOrders::AttackCell(uid, cellX, cellY)
							: HarnessOrders::Attack(uid, targetUid);
						acked = WriteAck(id,
							result == OrderResult::Ok ? "executed" : "rejected",
							capture ? HarnessOrders::CaptureReason(result)
								: enter ? HarnessOrders::EnterReason(result)
								: grind ? HarnessOrders::GrindReason(result)
								: HarnessOrders::AttackReason(result),
							requestedFrame, frame);
					}
				}
				else if (const TargetVerb* tv = FindTargetVerb(buf))
				{
					// The fourth state-mutating family, gated identically to
					// move / spawn / attack (single-player only -
					// HarnessOrders.h). Six verbs, one code path: each is a
					// single-target EventClass whose ack token says QUEUED and
					// nothing more - the engine's per-type Execute arm may
					// still decline after the event pops (an unowned Sell
					// target, a PowerOff on a type that drains nothing), and
					// that outcome is read from the sync dump, never from
					// here. Every non-Ok outcome is a terminal `rejected`.
					char argBuf[64];
					unsigned int uid = 0;
					bool argsOk = ReadKey(body, "uid", argBuf, sizeof(argBuf));
					if (argsOk)
						uid = static_cast<unsigned int>(std::strtoul(argBuf, nullptr, 10));

					EventType type = tv->Type;
					if (argsOk && tv->Type == EventType::PowerOn)
					{
						// `power` is the one verb with a second argument:
						// state=on|off picks PowerOn or PowerOff. Anything
						// else is a script error caught before queueing.
						if (!ReadKey(body, "state", argBuf, sizeof(argBuf)))
							argsOk = false;
						else if (std::strcmp(argBuf, "off") == 0)
							type = EventType::PowerOff;
						else if (std::strcmp(argBuf, "on") != 0)
							argsOk = false;
					}

					if (!argsOk)
					{
						acked = WriteAck(id, "rejected", tv->MissingArgs,
							requestedFrame, frame);
					}
					else
					{
						const OrderResult result = HarnessOrders::TargetEvent(uid, type);
						acked = WriteAck(id,
							result == OrderResult::Ok ? "executed" : "rejected",
							result == OrderResult::Ok ? tv->Queued : HarnessOrders::ResultReason(result),
							requestedFrame, frame);
					}
				}
				else if (std::strcmp(buf, "damage") == 0)
				{
					// Direct, like spawn: no event, the object's own
					// ReceiveDamage from this hook. The ack carries Health
					// read back either side of the call, so unlike the event
					// verbs `executed` here IS the effect - `damaged=125-to-25`
					// is a measurement, and a kill reads `-to-0`.
					char argBuf[64];
					unsigned int uid = 0;
					int hp = 0;
					bool argsOk = true;

					if (ReadKey(body, "uid", argBuf, sizeof(argBuf)))
						uid = static_cast<unsigned int>(std::strtoul(argBuf, nullptr, 10));
					else
						argsOk = false;

					if (ReadKey(body, "hp", argBuf, sizeof(argBuf)))
						hp = std::atoi(argBuf);
					else
						argsOk = false;

					if (!argsOk)
					{
						acked = WriteAck(id, "rejected", "missing-damage-args",
							requestedFrame, frame);
					}
					else if (hp <= 0)
					{
						// A negative amount HEALS in ReceiveDamage; the verb is
						// named damage and says so rather than doing the other.
						acked = WriteAck(id, "rejected", "bad-damage-hp",
							requestedFrame, frame);
					}
					else
					{
						int before = 0;
						int after = 0;
						const OrderResult result = HarnessOrders::Damage(uid, hp, &before, &after);
						if (result == OrderResult::Ok)
						{
							char reason[64];
							std::snprintf(reason, sizeof(reason), "damaged=%d-to-%d", before, after);
							acked = WriteAck(id, "executed", reason, requestedFrame, frame);
						}
						else
						{
							acked = WriteAck(id, "rejected",
								HarnessOrders::ResultReason(result), requestedFrame, frame);
						}
					}
				}
				else if (std::strcmp(buf, "grant") == 0
					|| std::strcmp(buf, "fire") == 0
					|| std::strcmp(buf, "sw-state") == 0)
				{
					// The superweapon verbs. grant and sw-state are direct; fire
					// queues a SpecialPlace event, so its `fire-queued` says
					// nothing about the launch. Every ack carries the weapon's
					// state as the verb found it (grant: after the call).
					char typeBuf[64];
					char argBuf[64];
					const char verb = buf[0] == 'g' ? 'g' : (buf[0] == 'f' ? 'f' : 's');
					int cellX = 0;
					int cellY = 0;
					bool ready = false;
					bool argsOk = ReadKey(body, "type", typeBuf, sizeof(typeBuf));

					if (verb == 'f')
					{
						if (ReadKey(body, "x", argBuf, sizeof(argBuf)))
							cellX = std::atoi(argBuf);
						else
							argsOk = false;
						if (ReadKey(body, "y", argBuf, sizeof(argBuf)))
							cellY = std::atoi(argBuf);
						else
							argsOk = false;
					}
					else if (verb == 'g' && ReadKey(body, "ready", argBuf, sizeof(argBuf)))
					{
						ready = std::strcmp(argBuf, "yes") == 0;
					}

					if (!argsOk)
					{
						acked = WriteAck(id, "rejected", "missing-sw-args", requestedFrame, frame);
					}
					else
					{
						SuperState st {};
						const SwResult result = verb == 'g'
							? HarnessOrders::Grant(typeBuf, ready, &st)
							: verb == 'f'
								? HarnessOrders::Fire(typeBuf, cellX, cellY, &st)
								: HarnessOrders::State(typeBuf, &st);

						if (result == SwResult::Ok)
						{
							char reason[128];
							std::snprintf(reason, sizeof(reason),
								"%s-sw=%d-present=%d-ready=%d-onetime=%d-suspended=%d-left=%d",
								verb == 'g' ? "granted" : verb == 'f' ? "fire-queued" : "state",
								st.Index, st.Present, st.Ready, st.OneTime, st.OnHold, st.TimeLeft);
							acked = WriteAck(id, "executed", reason, requestedFrame, frame);
						}
						else
						{
							acked = WriteAck(id, "rejected",
								HarnessOrders::ResultReason(result), requestedFrame, frame);
						}
					}
				}
				else if (std::strcmp(buf, "produce") == 0
					|| std::strcmp(buf, "suspend") == 0
					|| std::strcmp(buf, "abandon") == 0
					|| std::strcmp(buf, "place") == 0
					|| std::strcmp(buf, "build-state") == 0)
				{
					// The production verbs. All but build-state queue an event,
					// so their `-queued` says nothing about the factory; that is
					// read from the sync dump or a later build-state.
					char typeBuf[64];
					char argBuf[64];
					const bool isPlace = std::strcmp(buf, "place") == 0;
					const bool isState = std::strcmp(buf, "build-state") == 0;
					bool argsOk = ReadKey(body, "type", typeBuf, sizeof(typeBuf));
					bool hasCell = false;
					int cellX = -1;
					int cellY = -1;

					if (isPlace && ReadKey(body, "x", argBuf, sizeof(argBuf)))
					{
						cellX = std::atoi(argBuf);
						hasCell = true;
						if (ReadKey(body, "y", argBuf, sizeof(argBuf)))
							cellY = std::atoi(argBuf);
						else
							argsOk = false;
					}

					if (!argsOk)
					{
						acked = WriteAck(id, "rejected", "missing-production-args",
							requestedFrame, frame);
					}
					else if (isState)
					{
						BuildState st {};
						const ProdResult result = HarnessOrders::Build(typeBuf, &st);
						if (result == ProdResult::Ok)
						{
							char reason[96];
							std::snprintf(reason, sizeof(reason),
								"building-progress=%d-onhold=%d-suspended=%d-uid=%u",
								st.Progress, st.OnHold, st.Suspended, st.Uid);
							acked = WriteAck(id, "executed", reason, requestedFrame, frame);
						}
						else
						{
							acked = WriteAck(id,
								result == ProdResult::NoFactory ? "executed" : "rejected",
								HarnessOrders::ResultReason(result), requestedFrame, frame);
						}
					}
					else
					{
						const EventType type = buf[0] == 'p' && buf[1] == 'r' ? EventType::Produce
							: buf[0] == 's' ? EventType::Suspend
							: buf[0] == 'a' ? EventType::Abandon
							: EventType::Place;
						const ProdResult result = isPlace
							? HarnessOrders::Place(typeBuf, hasCell, cellX, cellY)
							: HarnessOrders::Production(typeBuf, type);
						char reason[32];
						std::snprintf(reason, sizeof(reason), "%s-queued", buf);
						acked = WriteAck(id,
							result == ProdResult::Ok ? "executed" : "rejected",
							result == ProdResult::Ok ? reason : HarnessOrders::ResultReason(result),
							requestedFrame, frame);
					}
				}
				else if (std::strcmp(buf, "sellcell") == 0)
				{
					char argBuf[64];
					int cellX = -1;
					int cellY = -1;
					bool argsOk = true;
					if (ReadKey(body, "x", argBuf, sizeof(argBuf)))
						cellX = std::atoi(argBuf);
					else
						argsOk = false;
					if (ReadKey(body, "y", argBuf, sizeof(argBuf)))
						cellY = std::atoi(argBuf);
					else
						argsOk = false;

					if (!argsOk)
					{
						acked = WriteAck(id, "rejected", "missing-sellcell-args",
							requestedFrame, frame);
					}
					else
					{
						const OrderResult result = HarnessOrders::SellCell(cellX, cellY);
						acked = WriteAck(id,
							result == OrderResult::Ok ? "executed" : "rejected",
							result == OrderResult::Ok ? "sellcell-queued" : HarnessOrders::ResultReason(result),
							requestedFrame, frame);
					}
				}
				else if (std::strcmp(buf, "guard") == 0)
				{
					char argBuf[64];
					if (!ReadKey(body, "uid", argBuf, sizeof(argBuf)))
					{
						acked = WriteAck(id, "rejected", "missing-guard-args",
							requestedFrame, frame);
					}
					else
					{
						const unsigned int uid = static_cast<unsigned int>(std::strtoul(argBuf, nullptr, 10));
						OrderResult result;
						const char* queued = "guard-queued";
						if (ReadKey(body, "target", argBuf, sizeof(argBuf)))
						{
							queued = "guard-area-queued";
							result = HarnessOrders::GuardObject(uid,
								static_cast<unsigned int>(std::strtoul(argBuf, nullptr, 10)));
						}
						else if (ReadKey(body, "x", argBuf, sizeof(argBuf)))
						{
							queued = "guard-area-queued";
							const int cellX = std::atoi(argBuf);
							const int cellY = ReadKey(body, "y", argBuf, sizeof(argBuf)) ? std::atoi(argBuf) : -1;
							result = HarnessOrders::GuardCell(uid, cellX, cellY);
						}
						else
							result = HarnessOrders::Guard(uid);
						acked = WriteAck(id,
							result == OrderResult::Ok ? "executed" : "rejected",
							result == OrderResult::Ok ? queued : HarnessOrders::ResultReason(result),
							requestedFrame, frame);
					}
				}
				else if (std::strcmp(buf, "attackmove") == 0 || std::strcmp(buf, "plan") == 0
					|| std::strcmp(buf, "plan-connect") == 0 || std::strcmp(buf, "plan-delete") == 0
					|| std::strcmp(buf, "plan-commit") == 0)
				{
					const char* verb = buf;
					const bool attackMove = std::strcmp(verb, "attackmove") == 0;
					const bool plan = std::strcmp(verb, "plan") == 0;
					const bool connect = std::strcmp(verb, "plan-connect") == 0;
					const bool del = std::strcmp(verb, "plan-delete") == 0;

					char argBuf[64];
					unsigned int uid = 0;
					bool hasTarget = false;
					unsigned int targetUid = 0;
					bool hasCell = false;
					int cellX = -1;
					int cellY = -1;
					const bool needsUid = attackMove || plan || connect;
					bool argsOk = true;
					if (needsUid)
					{
						argsOk = ReadKey(body, "uid", argBuf, sizeof(argBuf));
						if (argsOk)
							uid = static_cast<unsigned int>(std::strtoul(argBuf, nullptr, 10));
					}
					if (argsOk && (needsUid || del))
					{
						if (ReadKey(body, "target", argBuf, sizeof(argBuf)))
						{
							hasTarget = true;
							targetUid = static_cast<unsigned int>(std::strtoul(argBuf, nullptr, 10));
						}
						else if (ReadKey(body, "x", argBuf, sizeof(argBuf)))
						{
							hasCell = true;
							cellX = std::atoi(argBuf);
							cellY = ReadKey(body, "y", argBuf, sizeof(argBuf)) ? std::atoi(argBuf) : -1;
						}
						argsOk = hasTarget || hasCell;
					}

					if (!argsOk)
					{
						char reason[40];
						std::snprintf(reason, sizeof(reason), "missing-%s-args", verb);
						acked = WriteAck(id, "rejected", reason, requestedFrame, frame);
					}
					else
					{
						OrderResult result;
						if (attackMove)
							result = hasTarget ? HarnessOrders::AttackMoveObject(uid, targetUid)
								: HarnessOrders::AttackMoveCell(uid, cellX, cellY);
						else if (plan)
							result = hasTarget ? HarnessOrders::PlanObject(uid, targetUid)
								: HarnessOrders::PlanCell(uid, cellX, cellY);
						else if (connect)
							result = hasTarget ? HarnessOrders::PlanConnectObject(uid, targetUid)
								: HarnessOrders::PlanConnectCell(uid, cellX, cellY);
						else if (del)
							result = hasTarget ? HarnessOrders::PlanDeleteObject(targetUid)
								: HarnessOrders::PlanDeleteCell(cellX, cellY);
						else
							result = HarnessOrders::PlanCommit();

						char queued[40];
						std::snprintf(queued, sizeof(queued), "%s-queued", verb);
						acked = WriteAck(id,
							result == OrderResult::Ok ? "executed" : "rejected",
							result == OrderResult::Ok ? queued : HarnessOrders::ResultReason(result),
							requestedFrame, frame);
					}
				}
				else if (std::strcmp(buf, "select") == 0)
				{
					// Direct, like damage: the selection is changed in this
					// hook, and `selected=K-of-N` counts the Select calls that
					// returned true.
					char listBuf[16 * HarnessOrders::MaxSelect];
					unsigned int uids[HarnessOrders::MaxSelect];
					int count = 0;
					bool argsOk = ReadKey(body, "uids", listBuf, sizeof(listBuf));
					if (argsOk)
					{
						const char* p = listBuf;
						while (argsOk && *p)
						{
							char* end = nullptr;
							const unsigned long uid = std::strtoul(p, &end, 10);
							if (end == p || count == HarnessOrders::MaxSelect)
							{
								argsOk = false;
								break;
							}
							uids[count++] = static_cast<unsigned int>(uid);
							p = end;
							if (*p == ',')
								++p;
							else if (*p)
								argsOk = false;
						}
						argsOk = argsOk && count > 0;
					}

					if (!argsOk)
					{
						acked = WriteAck(id, "rejected", "missing-select-args", requestedFrame, frame);
					}
					else
					{
						int selected = 0;
						const OrderResult result = HarnessOrders::Select(uids, count, &selected);
						if (result == OrderResult::Ok)
						{
							char reason[40];
							std::snprintf(reason, sizeof(reason), "selected=%d-of-%d", selected, count);
							acked = WriteAck(id, "executed", reason, requestedFrame, frame);
						}
						else
						{
							acked = WriteAck(id, "rejected",
								HarnessOrders::ResultReason(result), requestedFrame, frame);
						}
					}
				}
				else if (std::strcmp(buf, "team") == 0 || std::strcmp(buf, "team-select") == 0
					|| std::strcmp(buf, "team-add") == 0)
				{
					// Direct: the key's own command body runs in this hook.
					const char* verb = buf;
					char argBuf[16];
					if (!ReadKey(body, "n", argBuf, sizeof(argBuf)))
					{
						char reason[40];
						std::snprintf(reason, sizeof(reason), "missing-%s-args", verb);
						acked = WriteAck(id, "rejected", reason, requestedFrame, frame);
					}
					else
					{
						char* end = nullptr;
						const long team = std::strtol(argBuf, &end, 10);
						const int n = (end == argBuf || *end) ? 0 : static_cast<int>(team);
						OrderResult result;
						if (std::strcmp(verb, "team") == 0)
							result = HarnessOrders::TeamCreate(n);
						else if (std::strcmp(verb, "team-select") == 0)
							result = HarnessOrders::TeamSelect(n);
						else
							result = HarnessOrders::TeamAdd(n);

						char done[40];
						std::snprintf(done, sizeof(done), "%s=%d", verb, n);
						acked = WriteAck(id,
							result == OrderResult::Ok ? "executed" : "rejected",
							result == OrderResult::Ok ? done : HarnessOrders::ResultReason(result),
							requestedFrame, frame);
					}
				}
				else if (std::strcmp(buf, "reveal") == 0)
				{
					// MapClass::Reveal @ 0x00577D90 EARLY-OUTS when the current
					// house's Visionary (+0x240) is already set, and it returns
					// without acting for any house that is not the current one.
					// Both make a silent no-op indistinguishable from a reveal,
					// so the flag is read either side and the transition is what
					// the ack reports -- an unrevealed capture registers badly
					// and reads as a stitcher fault.
					HouseClass* pHouse = HouseClass::CurrentPlayer;
					if (!pHouse)
					{
						acked = WriteAck(id, "rejected", "no-current-player",
							requestedFrame, frame);
					}
					else
					{
						const bool wasVisionary = pHouse->Visionary != 0;
						MapClass::Instance.Reveal(pHouse);
						const bool nowVisionary = pHouse->Visionary != 0;

						char reason[64];
						std::snprintf(reason, sizeof(reason), "visionary=%d-to-%d",
							wasVisionary ? 1 : 0, nowVisionary ? 1 : 0);
						acked = WriteAck(id, nowVisionary ? "executed" : "failed",
							reason, requestedFrame, frame);
					}
				}
				else if (std::strcmp(buf, "view") == 0)
				{
					// Args are CELL coordinates; the ack carries the pixel-space
					// TacticalPos the engine actually settled on. The driver
					// asks in cells and the stitcher reads back pixels, so
					// nothing has to re-derive the engine's own projection.
					char argBuf[64];
					int cellX = -1;
					int cellY = -1;
					bool argsOk = true;

					if (ReadKey(body, "x", argBuf, sizeof(argBuf)))
						cellX = std::atoi(argBuf);
					else
						argsOk = false;

					if (ReadKey(body, "y", argBuf, sizeof(argBuf)))
						cellY = std::atoi(argBuf);
					else
						argsOk = false;

					if (!argsOk)
					{
						acked = WriteAck(id, "rejected", "missing-view-args",
							requestedFrame, frame);
					}
					else if (!TacticalClass::Instance)
					{
						acked = WriteAck(id, "rejected", "no-tactical", requestedFrame, frame);
					}
					else
					{
						// Cell centre in leptons: 256 per cell, so +128 centres it.
						CoordStruct coord { cellX * 256 + 128, cellY * 256 + 128, 0 };
						TacticalClass::Instance->SetTacticalPosition(&coord);

						char reason[64];
						std::snprintf(reason, sizeof(reason), "tac=%d,%d",
							TacticalClass::Instance->TacticalPos.X,
							TacticalClass::Instance->TacticalPos.Y);
						acked = WriteAck(id, "executed", reason, requestedFrame, frame);
					}
				}
				else if (std::strcmp(buf, "screenshot") == 0)
				{
					ShotInfo shot;
					const bool written = WriteShot(sessionId, frame, id, shot);

					// The surface's OWN width and height ride the ack whether the
					// write worked or not: they are the only reading that says
					// what resolution the engine settled on, and a failed write
					// is exactly when that matters.
					char reason[96];
					std::snprintf(reason, sizeof(reason),
						"surface=%dx%dx%d,stride=%d,view=%d,%d,%d,%d,tac=%d,%d",
						shot.Width, shot.Height, shot.Bpp, shot.Stride,
						shot.ViewX, shot.ViewY, shot.ViewW, shot.ViewH,
						shot.TacX, shot.TacY);
					acked = WriteAck(id, written ? "executed" : "failed", reason,
						requestedFrame, frame);
				}
				else if (std::strcmp(buf, "fail-test") == 0)
				{
					// Exercises the fourth ack state so the controller's
					// handling of `failed` is proven in the same play session.
					acked = WriteAck(id, "failed", "deliberate-failure", requestedFrame, frame);
				}
				else if (std::strcmp(buf, "end") == 0)
				{
					acked = WriteAck(id, "executed", "end", requestedFrame, frame);
					if (acked)
					{
						ended = true;
						FlushObs();
						WriteStatus(frame);

						// Armed, not executed here: the exit happens one hook
						// invocation later so the end frame's own SYNC file is
						// written first. See the quitPending block in PerFrame.
						quitPending = HarnessProbe::QuitOnEnd;
					}
				}
				else
				{
					// A terminal rejection, never log-and-skip: an unknown verb
					// must not leave the controller waiting forever.
					acked = WriteAck(id, "rejected", "unknown-verb", requestedFrame, frame);
				}
			}
		}

		if (!acked)
		{
			// Could not record a terminal outcome - do NOT consume the command.
			ClearSeen(id);
			return false;
		}

		waitingSinceFrame = 0;
		lastConsumedId = id;
		if (!GetWriteTime(path, lastConsumedWrite))
			lastConsumedWrite.dwLowDateTime = lastConsumedWrite.dwHighDateTime = 0;

		// --- CONSUME. Rename .cmd -> .done only AFTER a terminal ack is on disk,
		// so the crash window can only ever duplicate an ack, never lose a
		// command. This is the second half of the 978-ack fix: even if the
		// scanner is somehow rewound, a consumed command no longer answers to
		// .cmd and cannot be re-acked. Renaming rather than deleting keeps the
		// staged command in the evidence bundle.
		//
		// A failed rename is NOT fatal - the ack is already written and
		// exactly-once still holds via seenMask and the monotonic scanner - but
		// it is counted, because it silently re-arms the rescan hazard.
		if (!MoveFileExA(path, donePath, MOVEFILE_REPLACE_EXISTING))
		{
			++consumeFailures;
			Debug::Log("[HarnessProbe] Could not rename %s -> .done (id=%d)\n", path, id);
		}
		return true;
	}

	void ResetSession()
	{
		// Flush the outgoing session's tail BEFORE dropping it on the floor -
		// the end of a session is exactly where the pause/dialog evidence sits.
		FlushObs();

		// MINT the identity. GetTickCount is monotonic within a process run, so
		// two sessions can never collide, and it cannot drift mid-game the way
		// Scenario->UniqueID does. Masked to stay positive so it round-trips
		// through "%d" and std::atoi in the command files.
		sessionId = static_cast<int>(GetTickCount() & 0x7FFFFFFF);
		sessionOpen = true;
		HarnessManifest::Write(HarnessProbe::Dir, sessionId);
		// NOTE: nextCommandId and seenMask are per-PROCESS and deliberately NOT
		// reset here. Rewinding them is what made the old build rescan a stale
		// inbox and emit a terminal ack per command per reset.
		hookInvocations = 0;
		framesAdvanced = 0;
		noAdvanceInvocations = 0;
		waitingSinceFrame = 0;
		lastConsumedId = 0;
		lastConsumedWrite.dwLowDateTime = 0;
		lastConsumedWrite.dwHighDateTime = 0;
		obsCount = 0;
		lastObsFlushFrame = 0;
		lastStatusFrame = 0;
		lastObsFlushTick = static_cast<unsigned int>(GetTickCount());
		lastStatusTick = lastObsFlushTick;
		ended = false;
		obsDropped = 0;
		flushFailures = 0;
		ackWriteFailures = 0;
		statusWriteFailures = 0;
		duplicatesSuppressed = 0;
		consumeFailures = 0;
		Debug::Log("[HarnessProbe] New session, id=%d (next command id stays %d)\n",
			sessionId, nextCommandId);
	}
}

void HarnessProbe::PerFrame()
{
	if (!Enable)
		return;

	ScenarioClass* pScenario = ScenarioClass::Instance;
	if (!pScenario)
		return;

	const int frame = Unsorted::CurrentFrame;
	if (frame < 0)
		return;

	// --- New-game boundary detection.
	//
	// We do NOT compare an engine field against a stored identity - that is the
	// bug that produced 978 acks for 7 commands, because Scenario->UniqueID
	// drifts constantly within a game (it is the object-ID allocator; see
	// HarnessProbe.h). We look only for a BOUNDARY, using two independent
	// signals, either sufficient on its own:
	//
	//   1. UniqueID decreased. Within a game it only ever increments; at scenario
	//      start it is reset DOWN to exactly 1,000,000 (0x683633). So a decrease
	//      is a proven new game, and unlike the frame test it still fires if a
	//      new game somehow starts at a higher frame than the old one ended.
	//   2. CurrentFrame decreased. The classic heuristic, kept as belt and braces.
	//
	// Sentinel windows: 0x4D7F42 and 0x4AD05F temporarily park -3 in UniqueID and
	// restore it afterwards. A negative reading is therefore never a boundary -
	// we neither test against it nor remember it.
	const int uniqueId = pScenario->UniqueID;
	const bool sentinel = (uniqueId < 0);

	bool newGame = !sessionOpen;
	if (!newGame && !sentinel && lastUniqueId >= 0 && uniqueId < lastUniqueId)
		newGame = true;
	if (!newGame && lastFrame >= 0 && frame < lastFrame)
		newGame = true;

	if (newGame)
	{
		dirsCreated = false;
		EnsureDirs();
		ResetSession();
		lastFrame = -1;
	}

	if (!sentinel)
		lastUniqueId = uniqueId;

	++hookInvocations;

	const bool advanced = (frame != lastFrame);
	if (advanced)
		++framesAdvanced;
	else
		++noAdvanceInvocations;
	lastFrame = frame;

	const unsigned int nowTick = static_cast<unsigned int>(GetTickCount());

	// --- Observation record.
	//
	// `esp` is the re-entrancy signal. MainLoop is re-entered from modal UI
	// pumps, but that re-entrancy is NOT observable as nesting of this
	// function: a pump entered earlier in the outer MainLoop has not yet
	// reached our hook, and one entered later has already left it, so our
	// handler is never on the stack twice. What DOES differ is the stack
	// depth - a nested MainLoop activation runs at a markedly lower ESP. So
	// re-entrancy shows up as records at the same frame in a distinctly
	// different ESP band.
	if (obsCount < HarnessProbe::MaxObsRecords)
	{
		ObsRecord& r = obsBuf[obsCount++];
		r.Session = sessionId;
		r.Frame = frame;
		r.PauseCount = static_cast<int>(pScenario->unknown_62C);
		r.Tick = nowTick;
		r.Esp = static_cast<unsigned int>(reinterpret_cast<uintptr_t>(_AddressOfReturnAddress()));
		r.IsPaused = static_cast<unsigned char>(pScenario->IsGamePaused ? 1 : 0);
		r.Flags = static_cast<unsigned char>(
			(OverFlagExit()     ? 0x01 : 0) |
			(OverFlagWon()      ? 0x02 : 0) |
			(OverFlagDefeated() ? 0x04 : 0) |
			(OverFlagAbort()    ? 0x08 : 0));
	}
	else
	{
		++obsDropped;
	}

	// --- Flush and heartbeat are keyed on WALL CLOCK as well as frames.
	// Frame-only gating would go silent during a modal dialog (the frame does
	// not advance there), which is precisely one of the windows we are
	// measuring - and a frozen status.txt reads as a dead engine to the
	// controller, aborting an expensive play session.
	if (obsCount >= HarnessProbe::MaxObsRecords ||
		frame - lastObsFlushFrame >= HarnessProbe::ObsFlushInterval ||
		nowTick - lastObsFlushTick >= HarnessProbe::ObsFlushMs)
	{
		FlushObs();
		lastObsFlushFrame = frame;
		lastObsFlushTick = nowTick;
	}

	if (frame - lastStatusFrame >= HarnessProbe::StatusInterval ||
		nowTick - lastStatusTick >= HarnessProbe::StatusMs)
	{
		WriteStatus(frame);
		lastStatusFrame = frame;
		lastStatusTick = nowTick;
	}

	// Deferred by exactly one invocation, and the delay is the point. SyncDump
	// hooks the SAME dispatch point (0x55DDA0) and Syringe chains it AFTER this
	// one, so quitting inside the `end` verb exits before the end frame's own
	// SYNC file is written -- measured 2026-08-19, the archive stopped at 2399
	// against a script that ends at 2400. Waiting one invocation lets that
	// write land first.
	if (quitPending)
	{
		Debug::Log("[HarnessProbe] QuitOnEnd: finalising the sync dump and exiting at frame %d\n", frame);
		FlushObs();
		SyncDump::Finish();
		std::exit(0);
	}

	if (ended)
		return;

	DuplicateWatch();

	// --- Bounded inbox service. At most MaxScanPerFrame probes per invocation
	// so we never do uncontrolled work on a render call.
	for (int scanned = 0; scanned < HarnessProbe::MaxScanPerFrame; ++scanned)
	{
		if (nextCommandId > HarnessProbe::MaxCommands)
		{
			// Visible overflow, not a silent stall.
			Debug::Log("[HarnessProbe] Command id cap (%d) reached; refusing further commands\n",
				HarnessProbe::MaxCommands);
			ended = true;
			WriteStatus(frame);
			break;
		}

		if (!TryConsumeCommand(nextCommandId, frame))
			break;

		++nextCommandId;

		if (ended)
			break;
	}
}

// Fourth Syringe tenant at the shared MainLoop dispatch point (SyncDump,
// ProtocolZero and CellDump already hook it; Syringe chains handlers). 5 stolen
// bytes = the full `mov ecx, 0xa8bc60` at 0x55DDA0; 6 would split the following
// call. This point sits after LogicClass::Update (0x55DC9E) and before the
// CurrentFrame increment (0x55DE81), i.e. post(F) with CurrentFrame == F.
DEFINE_HOOK(0x55DDA0, MainLoop_AfterRender__HarnessProbe, 0x5)
{
	HarnessProbe::PerFrame();
	return 0;
}

// Under the harness, on-screen messages are dropped: MessageListClass::AddMessage
// takes its own return-null exit. Under wine the list's expiry recursion
// (0x005D3F49 -> LinkClass::Remove) overflows the stack once a message is shown,
// e.g. a superweapon's "detected" notice. The list is UI; no simulation state
// reads it. 9 bytes: `mov edi, eax` and `mov eax, [esp+0x168]` after the
// 0x4A60D0 gate call.
DEFINE_HOOK(0x5D3BB8, MessageListClass_AddMessage__HarnessDrop, 0x9)
{
	return HarnessProbe::Enable ? 0x5D3BC5 : 0;
}
