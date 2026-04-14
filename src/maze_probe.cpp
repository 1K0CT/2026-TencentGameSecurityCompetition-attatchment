#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <winternl.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifndef CTL_CODE
#define CTL_CODE(DeviceType, Function, Method, Access) ( \
	((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method) )
#endif

constexpr ULONG SHADOWGATE_DEVICE_TYPE = 0x8001;
constexpr ULONG IOCTL_MAZE_MOVE = CTL_CODE(SHADOWGATE_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS); // 0x80012004
constexpr ULONG IOCTL_MAZE_RESET = CTL_CODE(SHADOWGATE_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS); // 0x80012008
constexpr ULONG IOCTL_MAZE_QUERY = CTL_CODE(SHADOWGATE_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS); // 0x8001200C

constexpr uint32_t kCheckMagic = 0xDEAD1337;
constexpr uint32_t kWinTag = 0x57494E21;
constexpr DWORD kLastErrOk = 0xC0DE0001;
constexpr DWORD kLastErrWall = 0xC0DE0000;
constexpr wchar_t kBridgeFilePath[] = L"C:\\maze_bridge\\maze_leak.txt";

constexpr int kMaxSide = 32;

struct MazeInfo {
	uint32_t width;
	uint32_t height;
	uint32_t entryX;
	uint32_t entryY;
	uint32_t exitX;
	uint32_t exitY;
};

struct MovePacket {
	uint32_t direction;
	uint32_t seq;
	uint32_t check;
};

enum class MoveDir : uint32_t {
	W = 0x52,
	A = 0x53,
	S = 0xD3,
	D = 0xD0,
};

enum class MoveResult : uint8_t {
	Unknown = 0,
	Wall = 1,
	Ok = 2,
};

struct Point {
	int16_t x;
	int16_t y;
};

struct DfsFrame {
	int16_t x;
	int16_t y;
	uint8_t nextDir;
	MoveDir fromDir;
};

struct MoveDecision {
	MoveResult result = MoveResult::Unknown;
	bool hitEventOk = false;
	bool hitEventWall = false;
	bool hitLastErrOk = false;
	bool hitLastErrWall = false;
	bool hitSemOk = false;
	bool hitSemWall = false;
	bool hitObjOk = false;
	bool hitObjWall = false;
	bool hitWinTag = false;
};

class Handle {
public:
	Handle() = default;
	explicit Handle(HANDLE h) : h_(h) {}
	~Handle() { reset(); }

	Handle(const Handle&) = delete;
	Handle& operator=(const Handle&) = delete;

	Handle(Handle&& other) noexcept : h_(other.h_) { other.h_ = nullptr; }
	Handle& operator=(Handle&& other) noexcept {
		if (this != &other) {
			reset();
			h_ = other.h_;
			other.h_ = nullptr;
		}
		return *this;
	}

	void reset(HANDLE h = nullptr) {
		if (h_ && h_ != INVALID_HANDLE_VALUE) {
			CloseHandle(h_);
		}
		h_ = h;
	}

	HANDLE get() const { return h_; }
	bool valid() const { return h_ && h_ != INVALID_HANDLE_VALUE; }

private:
	HANDLE h_ = nullptr;
};

static bool gVisited[kMaxSide][kMaxSide];
static bool gWallN[kMaxSide][kMaxSide];
static bool gWallS[kMaxSide][kMaxSide];
static bool gWallW[kMaxSide][kMaxSide];
static bool gWallE[kMaxSide][kMaxSide];

static bool gUseBridgeFile = true;
static std::wstring gBridgePath = kBridgeFilePath;
static uint64_t gBridgeReadOffset = 0;
static std::string gBridgeCarry;

enum class ProbeMode {
	Bridge,
	Native,
};

static bool equalsIgnoreCase(const wchar_t* a, const wchar_t* b)
{
	if (!a || !b) {
		return false;
	}
	while (*a && *b) {
		wchar_t ca = (*a >= L'A' && *a <= L'Z') ? (*a + (L'a' - L'A')) : *a;
		wchar_t cb = (*b >= L'A' && *b <= L'Z') ? (*b + (L'a' - L'A')) : *b;
		if (ca != cb) {
			return false;
		}
		++a;
		++b;
	}
	return (*a == 0 && *b == 0);
}

static bool parseModeFromArgs(int argc, wchar_t** argv, ProbeMode& mode)
{
	mode = ProbeMode::Bridge;
	if (argc < 2 || !argv[1]) {
		return true;
	}

	if (equalsIgnoreCase(argv[1], L"bridge")) {
		mode = ProbeMode::Bridge;
		return true;
	}
	if (equalsIgnoreCase(argv[1], L"native")) {
		mode = ProbeMode::Native;
		return true;
	}

	return false;
}

static bool parseBridgeLine(const std::string& line, uint32_t expectedSeq, MoveResult& out)
{
	if (line.empty()) {
		return false;
	}

	// New minimal format from WinDbg:
	// [Final Result] 0000 / 0001 / 0002
	size_t pFinal = line.find("[Final Result]");
	if (pFinal != std::string::npos) {
		size_t p = pFinal + std::strlen("[Final Result]");
		while (p < line.size() && (line[p] == ' ' || line[p] == '\t')) {
			++p;
		}
		size_t e = p;
		while (e < line.size() && ((line[e] >= '0' && line[e] <= '9') || (line[e] >= 'a' && line[e] <= 'f') || (line[e] >= 'A' && line[e] <= 'F'))) {
			++e;
		}
		if (e > p) {
			unsigned long v = std::strtoul(line.substr(p, e - p).c_str(), nullptr, 16);
			if (v == 0) {
				out = MoveResult::Ok;
				return true;
			}
			if (v == 1) {
				out = MoveResult::Wall;
				return true;
			}
			if (v == 2) {
				// Usually terminal state; for exploration treat as traversable.
				out = MoveResult::Ok;
				return true;
			}
		}
		return false;
	}

	size_t pRes = line.find("res=");
	if (pRes == std::string::npos || pRes + 4 >= line.size()) {
		return false;
	}

	// Optional seq check when writer provides it: seq=HEX or seq=DEC.
	size_t pSeq = line.find("seq=");
	if (pSeq != std::string::npos) {
		size_t s = pSeq + 4;
		size_t e = s;
		while (e < line.size() && ((line[e] >= '0' && line[e] <= '9') || (line[e] >= 'a' && line[e] <= 'f') || (line[e] >= 'A' && line[e] <= 'F') || line[e] == 'x' || line[e] == 'X')) {
			++e;
		}
		if (e > s) {
			std::string tok = line.substr(s, e - s);
			uint32_t seqVal = 0;
			if (tok.rfind("0x", 0) == 0 || tok.rfind("0X", 0) == 0) {
				seqVal = static_cast<uint32_t>(std::strtoul(tok.c_str() + 2, nullptr, 16));
			} else {
				// Treat no-prefix token as hex to align with WinDbg default %x style.
				seqVal = static_cast<uint32_t>(std::strtoul(tok.c_str(), nullptr, 16));
			}
			if (seqVal != expectedSeq) {
				return false;
			}
		}
	}

	char r = line[pRes + 4];
	if (r == '0') {
		out = MoveResult::Ok;
		return true;
	}
	if (r == '1') {
		out = MoveResult::Wall;
		return true;
	}
	return false;
}

static bool waitBridgeResult(uint32_t seq, MoveResult& out)
{
	DWORD start = GetTickCount();
	out = MoveResult::Unknown;

	while (GetTickCount() - start < 1000) {
		HANDLE h = CreateFileW(
			gBridgePath.c_str(),
			GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr,
			OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL,
			nullptr);

		if (h != INVALID_HANDLE_VALUE) {
			LARGE_INTEGER size{};
			if (GetFileSizeEx(h, &size)) {
				uint64_t fsz = static_cast<uint64_t>(size.QuadPart);
				if (fsz < gBridgeReadOffset) {
					gBridgeReadOffset = 0;
					gBridgeCarry.clear();
				}

				if (fsz > gBridgeReadOffset) {
					LARGE_INTEGER pos{};
					pos.QuadPart = static_cast<LONGLONG>(gBridgeReadOffset);
					(void)SetFilePointerEx(h, pos, nullptr, FILE_BEGIN);

					std::string chunk;
					chunk.resize(static_cast<size_t>(fsz - gBridgeReadOffset));
					DWORD rd = 0;
					if (!chunk.empty() && ReadFile(h, &chunk[0], static_cast<DWORD>(chunk.size()), &rd, nullptr) && rd > 0) {
						chunk.resize(rd);
						gBridgeReadOffset += rd;

						std::string all = gBridgeCarry + chunk;
						size_t startPos = 0;
						size_t nl = 0;
						while ((nl = all.find('\n', startPos)) != std::string::npos) {
							std::string line = all.substr(startPos, nl - startPos);
							if (!line.empty() && line.back() == '\r') {
								line.pop_back();
							}
							MoveResult r;
							if (parseBridgeLine(line, seq, r)) {
								CloseHandle(h);
								out = r;
								return true;
							}
							startPos = nl + 1;
						}
						gBridgeCarry = all.substr(startPos);
					}
				}
			}
			CloseHandle(h);
		}

		Sleep(2);
	}

	return false;
}

static std::string dirToString(MoveDir dir) {
	switch (dir) {
	case MoveDir::W: return "W";
	case MoveDir::A: return "A";
	case MoveDir::S: return "S";
	case MoveDir::D: return "D";
	default: return "?";
	}
}

static MoveDir reverseDir(MoveDir dir) {
	switch (dir) {
	case MoveDir::W: return MoveDir::S;
	case MoveDir::S: return MoveDir::W;
	case MoveDir::A: return MoveDir::D;
	case MoveDir::D: return MoveDir::A;
	default: return MoveDir::W;
	}
}

static void stepDelta(MoveDir dir, int16_t& dx, int16_t& dy) {
	dx = 0;
	dy = 0;
	switch (dir) {
	case MoveDir::W: dy = -1; break;
	case MoveDir::S: dy = 1; break;
	case MoveDir::A: dx = -1; break;
	case MoveDir::D: dx = 1; break;
	default: break;
	}
}

static bool inBounds(int16_t x, int16_t y, uint32_t w, uint32_t h) {
	return x >= 0 && y >= 0 && static_cast<uint32_t>(x) < w && static_cast<uint32_t>(y) < h;
}

static void setWall(int16_t x, int16_t y, MoveDir dir) {
	switch (dir) {
	case MoveDir::W: gWallN[y][x] = true; break;
	case MoveDir::A: gWallW[y][x] = true; break;
	case MoveDir::D: gWallE[y][x] = true; break;
	case MoveDir::S: gWallS[y][x] = true; break;
	default: break;
	}
}

static bool openFirstEvent(const std::vector<std::wstring>& names, Handle& out) {
	for (const auto& n : names) {
		HANDLE h = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, n.c_str());
		if (h) {
			out.reset(h);
			std::wprintf(L"[probe] opened event %ls\n", n.c_str());
			return true;
		}
	}
	return false;
}

static bool openFirstSemaphore(const std::vector<std::wstring>& names, Handle& out) {
	for (const auto& n : names) {
		HANDLE h = OpenSemaphoreW(SYNCHRONIZE | SEMAPHORE_MODIFY_STATE, FALSE, n.c_str());
		if (h) {
			out.reset(h);
			std::wprintf(L"[probe] opened semaphore %ls\n", n.c_str());
			return true;
		}
	}
	return false;
}

static bool openTargetDevice(Handle& dev) {
	HANDLE h = CreateFileW(LR"(\\.\ShadowGate)", GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) {
		return false;
	}
	dev.reset(h);
	return true;
}

static bool sendIoctl(HANDLE dev, DWORD code, void* inBuf, DWORD inLen, void* outBuf, DWORD outLen, DWORD& bytesRet) {
	return DeviceIoControl(dev, code, inBuf, inLen, outBuf, outLen, &bytesRet, nullptr) != FALSE;
}

static bool queryMazeInfo(HANDLE dev, MazeInfo& info) {
	std::memset(&info, 0, sizeof(info));
	DWORD ret = 0;
	return sendIoctl(dev, IOCTL_MAZE_QUERY, nullptr, 0, &info, sizeof(info), ret) && ret >= sizeof(MazeInfo);
}

static bool resetMaze(HANDLE dev) {
	DWORD ret = 0;
	return sendIoctl(dev, IOCTL_MAZE_RESET, nullptr, 0, nullptr, 0, ret);
}

static uint32_t drainSemaphore(HANDLE sem, uint32_t maxDrain) {
	if (!sem || sem == INVALID_HANDLE_VALUE) {
		return 0;
	}
	uint32_t c = 0;
	while (c < maxDrain) {
		DWORD w = WaitForSingleObject(sem, 0);
		if (w != WAIT_OBJECT_0) {
			break;
		}
		++c;
	}
	return c;
}

static bool installThreadHandleLeakAnchor(Handle& outThreadHandle) {
	HANDLE th = OpenThread(THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId());
	if (!th) {
		std::printf("[probe] OpenThread failed: %lu\n", GetLastError());
		return false;
	}
	outThreadHandle.reset(th);

	auto* teb = reinterpret_cast<uint8_t*>(NtCurrentTeb());
	// Based on reversing notes: driver reads a handle from TEB+0x1748.
	*reinterpret_cast<HANDLE*>(teb + 0x1748) = outThreadHandle.get();
	return true;
}

static void clearChannels(HANDLE evtOk, HANDLE evtWall, HANDLE semA, HANDLE semB) {
	if (evtOk) {
		ResetEvent(evtOk);
	}
	if (evtWall) {
		ResetEvent(evtWall);
	}
	(void)drainSemaphore(semA, 64);
	(void)drainSemaphore(semB, 64);
	SetLastError(ERROR_SUCCESS);
}

static MoveDecision decodeSignals(
	bool evOk,
	bool evWall,
	DWORD le,
	uint32_t semA,
	uint32_t semB,
	bool objValid,
	bool objIsOk,
	const uint8_t* outBuf,
	size_t outLen) {
	MoveDecision d;
	d.hitEventOk = evOk;
	d.hitEventWall = evWall;
	d.hitLastErrOk = (le == kLastErrOk);
	d.hitLastErrWall = (le == kLastErrWall);
	d.hitSemOk = (semA != 0);
	d.hitSemWall = (semB != 0);
	d.hitObjOk = objValid && objIsOk;
	d.hitObjWall = objValid && !objIsOk;

	if (outBuf && outLen >= 0x40) {
		uint32_t tag = *reinterpret_cast<const uint32_t*>(outBuf + 0x3C);
		d.hitWinTag = (tag == kWinTag);
	}

	bool ok = d.hitEventOk || d.hitLastErrOk || d.hitSemOk || d.hitObjOk || d.hitWinTag;
	bool wall = d.hitEventWall || d.hitLastErrWall || d.hitSemWall || d.hitObjWall;

	if (ok && !wall) {
		d.result = MoveResult::Ok;
	} else if (wall && !ok) {
		d.result = MoveResult::Wall;
	} else if (d.hitWinTag) {
		d.result = MoveResult::Ok;
	} else {
		d.result = MoveResult::Unknown;
	}
	return d;
}

static MoveDecision moveOnce(
	HANDLE dev,
	HANDLE evtOk,
	HANDLE evtWall,
	HANDLE semA,
	HANDLE semB,
	HANDLE threadLeakHandle,
	uint32_t direction,
	uint32_t seq,
	uint8_t* out84)
{
	MovePacket pkt{};
	std::array<uint8_t, 0x84> outBuf{};

	pkt.direction = direction;
	pkt.seq = seq;
	pkt.check = pkt.direction ^ pkt.seq ^ kCheckMagic;

	// Use alternating baseline to detect whether object-handle flag channel actually fired this step.
	bool objChannelEnabled = (threadLeakHandle != nullptr && threadLeakHandle != INVALID_HANDLE_VALUE);
	bool baselineObjOk = false;
	if (objChannelEnabled) {
		DWORD setMask = HANDLE_FLAG_PROTECT_FROM_CLOSE;
		DWORD setFlags = ((seq & 1u) != 0) ? HANDLE_FLAG_PROTECT_FROM_CLOSE : 0;
		baselineObjOk = (setFlags != 0);
		if (!SetHandleInformation(threadLeakHandle, setMask, setFlags)) {
			objChannelEnabled = false;
			baselineObjOk = false;
		}
	}

	clearChannels(evtOk, evtWall, semA, semB);

	DWORD ret = 0;
	if (!sendIoctl(dev, IOCTL_MAZE_MOVE, &pkt, sizeof(pkt), outBuf.data(), static_cast<DWORD>(outBuf.size()), ret)) {
		std::printf("[probe] move ioctl failed seq=%u gle=%lu\n", seq, GetLastError());
		return MoveDecision{};
	}

	if (out84) {
		std::memcpy(out84, outBuf.data(), outBuf.size());
	}

	if (gUseBridgeFile) {
		MoveResult bridge = MoveResult::Unknown;
		if (waitBridgeResult(seq, bridge)) {
			MoveDecision d;
			d.result = bridge;
			std::printf("[move-bridge] seq=%u dir=0x%02X result=%d\n", seq, direction, static_cast<int>(bridge));
			return d;
		}

		std::printf("[move-bridge] seq=%u dir=0x%02X timeout waiting bridge file\n", seq, direction);
		return MoveDecision{};
	}

	MoveDecision best;
	for (int spin = 0; spin < 120; ++spin) {
		bool evOk = (WaitForSingleObject(evtOk, 0) == WAIT_OBJECT_0);
		bool evWall = (WaitForSingleObject(evtWall, 0) == WAIT_OBJECT_0);
		if (evOk) {
			ResetEvent(evtOk);
		}
		if (evWall) {
			ResetEvent(evtWall);
		}

		uint32_t semOk = drainSemaphore(semA, 16);
		uint32_t semWall = drainSemaphore(semB, 16);
		DWORD le = GetLastError();

		DWORD flags = 0;
		bool objValid = false;
		bool objNowOk = false;
		if (objChannelEnabled) {
			if (GetHandleInformation(threadLeakHandle, &flags)) {
				objNowOk = ((flags & HANDLE_FLAG_PROTECT_FROM_CLOSE) != 0);
				objValid = (objNowOk != baselineObjOk);
			}
		}

		MoveDecision d = decodeSignals(evOk, evWall, le, semOk, semWall, objValid, objNowOk, outBuf.data(), outBuf.size());
		if (d.result != MoveResult::Unknown) {
			std::printf("[move] seq=%u dir=0x%02X result=%d ev(%d,%d) le=%08lX sem(%u,%u) hflag=0x%lX win=%d\n",
				seq,
				direction,
				static_cast<int>(d.result),
				d.hitEventOk ? 1 : 0,
				d.hitEventWall ? 1 : 0,
				le,
				semOk,
				semWall,
				flags,
				d.hitWinTag ? 1 : 0);
			return d;
		}

		best = d;
		Sleep(1);
	}

	std::printf("[move] seq=%u dir=0x%02X result=UNKNOWN\n", seq, direction);
	return best;
}

static bool replayPath(
	HANDLE dev,
	HANDLE evtOk,
	HANDLE evtWall,
	HANDLE semA,
	HANDLE semB,
	HANDLE threadLeakHandle,
	const std::vector<MoveDir>& path,
	uint32_t& seq)
{
	// Replay can miss a leak channel at any step; restart from reset a few times before declaring failure.
	for (int attempt = 0; attempt < 6; ++attempt) {
		if (!resetMaze(dev)) {
			return false;
		}

		bool pass = true;
		seq = 0;
		for (MoveDir d : path) {
			auto mr = moveOnce(dev, evtOk, evtWall, semA, semB, threadLeakHandle, static_cast<uint32_t>(d), seq++, nullptr);
			if (mr.result != MoveResult::Ok) {
				pass = false;
				break;
			}
		}

		if (pass) {
			return true;
		}
	}

	return false;
}

static MoveResult resolveUnknownByReplay(
	HANDLE dev,
	HANDLE evtOk,
	HANDLE evtWall,
	HANDLE semA,
	HANDLE semB,
	HANDLE threadLeakHandle,
	const std::vector<MoveDir>& pathToCurrent,
	MoveDir dir,
	uint32_t& seq)
{
	for (int i = 0; i < 4; ++i) {
		if (!replayPath(dev, evtOk, evtWall, semA, semB, threadLeakHandle, pathToCurrent, seq)) {
			return MoveResult::Unknown;
		}
		auto d = moveOnce(dev, evtOk, evtWall, semA, semB, threadLeakHandle, static_cast<uint32_t>(dir), seq++, nullptr);
		if (d.result != MoveResult::Unknown) {
			return d.result;
		}
	}
	return MoveResult::Unknown;
}

static void dumpMap(uint32_t w, uint32_t h, Point entry, Point exitp) {
	std::printf("[map] %ux%u\n", w, h);
	for (uint32_t y = 0; y < h; ++y) {
		for (uint32_t x = 0; x < w; ++x) {
			char c = '#';
			if (x == static_cast<uint32_t>(entry.x) && y == static_cast<uint32_t>(entry.y)) {
				c = 'S';
			} else if (x == static_cast<uint32_t>(exitp.x) && y == static_cast<uint32_t>(exitp.y)) {
				c = 'E';
			} else if (gVisited[y][x]) {
				c = '.';
			}
			std::putchar(c);
		}
		std::putchar('\n');
	}
}

static bool exploreMaze(HANDLE dev, HANDLE evtOk, HANDLE evtWall, HANDLE semA, HANDLE semB, HANDLE threadLeakHandle) {
	MazeInfo info{};
	if (!queryMazeInfo(dev, info)) {
		std::printf("[probe] query maze info failed, gle=%lu\n", GetLastError());
		return false;
	}

	if (info.width == 0 || info.height == 0 || info.width > kMaxSide || info.height > kMaxSide) {
		std::printf("[probe] invalid maze size: %u x %u\n", info.width, info.height);
		return false;
	}

	if (!resetMaze(dev)) {
		std::printf("[probe] reset failed, gle=%lu\n", GetLastError());
		return false;
	}

	std::memset(gVisited, 0, sizeof(gVisited));
	std::memset(gWallN, 0, sizeof(gWallN));
	std::memset(gWallS, 0, sizeof(gWallS));
	std::memset(gWallW, 0, sizeof(gWallW));
	std::memset(gWallE, 0, sizeof(gWallE));

	std::vector<DfsFrame> stack;
	std::vector<MoveDir> path;

	Point entry{ static_cast<int16_t>(info.entryX), static_cast<int16_t>(info.entryY) };
	Point exitp{ static_cast<int16_t>(info.exitX), static_cast<int16_t>(info.exitY) };

	stack.push_back(DfsFrame{ entry.x, entry.y, 0, MoveDir::W });
	gVisited[entry.y][entry.x] = true;

	uint32_t seq = 0;
	const std::array<MoveDir, 4> dirs = { MoveDir::W, MoveDir::A, MoveDir::S, MoveDir::D };

	while (!stack.empty()) {
		DfsFrame& cur = stack.back();

		if (cur.nextDir >= dirs.size()) {
			if (stack.size() == 1) {
				break;
			}
			MoveDir back = reverseDir(cur.fromDir);
			auto d = moveOnce(dev, evtOk, evtWall, semA, semB, threadLeakHandle, static_cast<uint32_t>(back), seq++, nullptr);
			if (d.result == MoveResult::Unknown) {
				if (!replayPath(dev, evtOk, evtWall, semA, semB, threadLeakHandle, path, seq)) {
					std::printf("[probe] replay failed on backtrack\n");
					return false;
				}
			}
			stack.pop_back();
			if (!path.empty()) {
				path.pop_back();
			}
			continue;
		}

		MoveDir dir = dirs[cur.nextDir++];
		int16_t dx = 0, dy = 0;
		stepDelta(dir, dx, dy);

		int16_t nx = static_cast<int16_t>(cur.x + dx);
		int16_t ny = static_cast<int16_t>(cur.y + dy);

		auto d = moveOnce(dev, evtOk, evtWall, semA, semB, threadLeakHandle, static_cast<uint32_t>(dir), seq++, nullptr);
		MoveResult mr = d.result;
		if (mr == MoveResult::Unknown) {
			mr = resolveUnknownByReplay(dev, evtOk, evtWall, semA, semB, threadLeakHandle, path, dir, seq);
		}

		if (mr == MoveResult::Wall) {
			setWall(cur.x, cur.y, dir);
			continue;
		}

		if (mr != MoveResult::Ok) {
			std::printf("[probe] unresolved unknown at (%d,%d) dir=%s\n", cur.x, cur.y, dirToString(dir).c_str());
			if (!replayPath(dev, evtOk, evtWall, semA, semB, threadLeakHandle, path, seq)) {
				std::printf("[probe] replay failed after unknown\n");
				return false;
			}
			continue;
		}

		if (!inBounds(nx, ny, info.width, info.height)) {
			std::printf("[probe] out of bounds move (%d,%d)->(%d,%d), rollback\n", cur.x, cur.y, nx, ny);
			auto rb = moveOnce(dev, evtOk, evtWall, semA, semB, threadLeakHandle, static_cast<uint32_t>(reverseDir(dir)), seq++, nullptr);
			if (rb.result == MoveResult::Unknown) {
				(void)replayPath(dev, evtOk, evtWall, semA, semB, threadLeakHandle, path, seq);
			}
			continue;
		}

		if (!gVisited[ny][nx]) {
			gVisited[ny][nx] = true;
			stack.push_back(DfsFrame{ nx, ny, 0, dir });
			path.push_back(dir);
			continue;
		}

		auto rb = moveOnce(dev, evtOk, evtWall, semA, semB, threadLeakHandle, static_cast<uint32_t>(reverseDir(dir)), seq++, nullptr);
		if (rb.result == MoveResult::Unknown) {
			(void)replayPath(dev, evtOk, evtWall, semA, semB, threadLeakHandle, path, seq);
		}
	}

	dumpMap(info.width, info.height, entry, exitp);
	return true;
}

int wmain(int argc, wchar_t** argv) {
	ProbeMode mode;
	if (!parseModeFromArgs(argc, argv, mode)) {
		std::wprintf(L"Usage: maze_probe_usermode.exe [bridge|native]\n");
		std::wprintf(L"  bridge: use WinDbg bridge file as result source (default)\n");
		std::wprintf(L"  native: use in-process channels (Event/LastError/Semaphore/ObjectFlag)\n");
		return 1;
	}

	gUseBridgeFile = (mode == ProbeMode::Bridge);

	Handle dev;
	if (!openTargetDevice(dev)) {
		std::printf("[probe] open \\\\.\\ShadowGate failed: %lu\n", GetLastError());
		return 1;
	}

	Handle evtOk;
	Handle evtWall;
	Handle semA;
	Handle semB;
	Handle threadHandle;

	if (gUseBridgeFile) {
		std::wprintf(L"[probe] mode=bridge, source=%ls\n", gBridgePath.c_str());

		// Ensure bridge directory exists; writer side (WinDbg) appends to this file.
		(void)CreateDirectoryW(L"C:\\maze_bridge", nullptr);

		HANDLE f = CreateFileW(gBridgePath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE) {
			std::wprintf(L"[probe] cannot open bridge file: %ls gle=%lu\n", gBridgePath.c_str(), GetLastError());
			return 1;
		}
		LARGE_INTEGER pos{};
		pos.QuadPart = 0;
		(void)SetFilePointerEx(f, pos, nullptr, FILE_END);
		LARGE_INTEGER cur{};
		if (GetFileSizeEx(f, &cur)) {
			gBridgeReadOffset = static_cast<uint64_t>(cur.QuadPart);
		}
		CloseHandle(f);
	} else {
		std::wprintf(L"[probe] mode=native\n");
	}

	// Open all channels in both modes; bridge mode treats them as diagnostics.
	(void)openFirstEvent({ L"Global\\MazeMoveOK", L"MazeMoveOK" }, evtOk);
	(void)openFirstEvent({ L"Global\\MazeMoveWall", L"MazeMoveWall" }, evtWall);
	(void)openFirstSemaphore({
			L"Global\\{A7F3B2C1-9E4D-4C8A-B5D6-1F2E3A4B5C6D}",
			L"{A7F3B2C1-9E4D-4C8A-B5D6-1F2E3A4B5C6D}" }, semA);
	(void)openFirstSemaphore({
			L"Global\\{B8E2C3D0-0F5A-5D9B-C6E7-2A3F4B5C6D7E}",
			L"{B8E2C3D0-0F5A-5D9B-C6E7-2A3F4B5C6D7E}" }, semB);
	(void)installThreadHandleLeakAnchor(threadHandle);

	bool ok = exploreMaze(dev.get(), evtOk.get(), evtWall.get(), semA.get(), semB.get(), threadHandle.get());
	std::printf("[probe] done, status=%s\n", ok ? "OK" : "FAIL");
	return ok ? 0 : 2;
}
