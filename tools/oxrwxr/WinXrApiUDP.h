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
#pragma comment(lib, "ws2_32.lib")
#include <winsock2.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// Optional 128-byte tail following the WXR7 pose records. Eye transforms
// are relative to VIEW, not another copy of the tracked world pose.
struct WxrDisplay {
	enum : uint32_t { Eyes = 1, Bounds = 2, Render = 4, Timing = 8, Lead = 16 };
	char magic[4]{};
	uint32_t flags{};
	int64_t predicted{}, period{}, lead{};
	float width{}, height{};
	float eyes[2][11]{}; // position xyz, orientation xyzw, FOV left right up down
	bool extended() const { return magic[3] == 8; }
};
static_assert(sizeof(WxrDisplay) == 128);

// One pair of spaces the host located
struct WxrHostPose {
	int space = 0;
	int baseSpace = 0;
	float pose[7] = {};     // position xyz, orientation xyzw; an all-zero orientation means not located
	float velocity[7] = {}; // XrSpaceVelocityFlags, linear xyz, angular xyz
};

// The host's tracking packet, read once when it arrives instead of on every xrWaitFrame
struct WxrHostState {
	float floats[12] = {}; // sticks LX LY RX RY, L trigger, L grip, R trigger, R grip, IPD, FOV h, FOV v, refresh rate
	int frameId = 0;
	int recenterId = 0;
	bool buttons[19] = {};
	std::vector<WxrHostPose> poses;
	WxrDisplay display;
	int64_t receivedCounter{};
};

class WinXrApiUDP {
public:
	WinXrApiUDP();
	~WinXrApiUDP();
	bool HasSocket() const { return udpSocket != INVALID_SOCKET; }
	void SendData(const std::string& message) const;
	bool GetState(WxrHostState& out, int64_t lastDisplayTime = 0);
	WxrDisplay GetDisplay();

private:
	void Receive(int timeoutMs);
	bool started = false;
	SOCKET udpSocket = INVALID_SOCKET;
	SOCKET udpSendSocket = INVALID_SOCKET;
	bool hasState = false;
	WxrHostState state, scratch;
	std::mutex mtx;
};
