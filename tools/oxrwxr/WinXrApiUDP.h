/*
 * Copyright (C) 2024-2026 WinlatorXR
 *
 * This file is part of WinlatorXR.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
#include <winsock2.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// Optional trailer from XrVersion07. Serialized little-endian in the Android host,
// copied with memcpy here because the pose array can end on a 4-byte boundary.
struct WxrDisplay {
	enum : uint32_t { Eyes = 1, Bounds = 2, Render = 4, Timing = 8, Lead = 16, Locations = 32 };
	char magic[4]{};
	uint32_t flags = 0; // High 16 bits carry XrViewStateFlags.
	int64_t displayTime = 0; // Native XrTime. Only deltas are portable across clocks.
	int64_t period = 0;
	int64_t lead = 0; // Time to display as measured by the headset at send time
	float width = 0, height = 0;
	struct Eye {
		float position[3], orientation[4], fov[4]; // VIEW relative, xyzw, left/right/up/down
	} eyes[2]{};

	bool extended() const { return magic[3] == 8; }
	bool timed() const {
		// Ignore unusable periods rather than blocking the guest on a bad sample.
		return (flags & Timing) && displayTime > 0 && period >= 1000000 && period <= 100000000;
	}
};
static_assert(sizeof(WxrDisplay) == 128);

// One pair of spaces the host located
struct WxrHostPose {
	int space = 0;
	int baseSpace = 0;
	float pose[7] = {};     // position xyz, orientation xyzw; an all-zero orientation means not located
	float velocity[7] = {}; // XrSpaceVelocityFlags, linear xyz, angular xyz
};

// The latest complete tracking packet received from the host
struct WxrHostState {
	float floats[12] = {}; // sticks LX LY RX RY, L trigger, L grip, R trigger, R grip, IPD, FOV h, FOV v, refresh rate
	int frameId = 0;
	int recenterId = 0;
	bool buttons[19] = {};
	std::vector<WxrHostPose> poses;
	std::vector<uint8_t> locations; // Optional XrSpaceLocationFlags in pose order
	WxrDisplay display;
};

class WinXrApiUDP
{
public:
	static constexpr ULONGLONG HeartbeatMs = 500;
	WinXrApiUDP();
	~WinXrApiUDP();
	void SendData(const std::string& data);
	bool GetState(WxrHostState& out, int64_t lastDisplayTime = 0);
	WxrDisplay GetDisplay();
	bool HasSocket() const { return udpSocket != INVALID_SOCKET; }

private:
	void ReadPending();
	bool started = false;
	SOCKET udpSocket = INVALID_SOCKET;
	std::mutex mtx;
	WxrHostState state, scratch;
	bool hasState = false;
	ULONGLONG lastPacketMs = 0;
};
