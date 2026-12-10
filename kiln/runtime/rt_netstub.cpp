// PocketKiln runtime - an offline stand-in for gMotor2's Net.dll (GTR2 and other SimBin/ISI games of its time).
// SPDX-License-Identifier: MIT
//
// Net.dll is the game's online layer: the lobby and its rooms (CINet), the LAN/Internet server list (CNet) and the
// online garage of shared setups (CGarageOnline). It's built against MFC 10, which the game folder doesn't carry, so it
// isn't recompiled: its classes' methods answer here as when no connection can be made. Constructors return the object
// (the game allocates it), methods report failure or nothing found, strings are empty.
//
// The functions are C++ methods (thiscall: the object in ecx, the arguments on the stack, removed by the callee), named
// as the game imports them. Their argument counts come from those names.
#include "rt_host.h"

namespace krt {

namespace {

uint32_t g_empty;   // an empty string in guest memory, for methods that return one

template <int N> void self(KCpu* c) { ret(c, N, c->ecx); }        // a constructor: the object
template <int N> void zero(KCpu* c) { ret(c, N, 0); }             // false, 0, nothing
template <int N> void fail(KCpu* c) { ret(c, N, 0xFFFFFFFFu); }   // an error code
template <int N> void text(KCpu* c) {                             // an empty string
    if (!g_empty) g_empty = galloc(16, true);
    ret(c, N, g_empty);
}

const struct { const char* name; HostFn fn; } kNet[] = {
    {"??0CINet@@QAE@PADPAX111111111111111111100000000000000@Z", self<35>},
    {"??0CGarageOnline@@QAE@PAVCINet@@PAX1PAD2222222H_N23@Z", self<15>},
    {"??1CINet@@QAE@XZ", zero<0>},
    {"??1CGarageOnline@@QAE@XZ", zero<0>},
    {"?Logout@CINet@@QAEJXZ", fail<0>},
    {"?NextSession@CINet@@QAEJH@Z", fail<1>},
    {"?IsSubscriptionServer@CINet@@QAE_NXZ", zero<0>},
    {"?CreateRoom@CINet@@QAEJ_NPAD1HH01H0HHHHHHHJ0JJ@Z", fail<20>},
    {"?RoomExists@CINet@@QAE_NPAD@Z", zero<1>},
    {"?PopulatingRooms@CINet@@QAE?C_NXZ", zero<0>},
    {"?Register@CINet@@QAEJPAD000@Z", fail<4>},
    {"?ReLogin@CINet@@QAEJPAD00_N@Z", fail<4>},
    {"?SetConnectionClosedCallback@CINet@@QAEXPAX@Z", zero<1>},
    {"?LeaveRoom@CINet@@QAEJPAD@Z", fail<1>},
    {"?NextTrack@CINet@@QAEJPAD@Z", fail<1>},
    {"?Login@CINet@@QAEJPAD00_N11110@Z", fail<9>},
    {"?SetLobbyTimeout@CINet@@QAEXH@Z", zero<1>},
    {"?SetDedicated@CINet@@QAEX_N@Z", zero<1>},
    {"?SetDifficulty@CINet@@QAEXE@Z", zero<1>},
    {"?SetServerName@CINet@@QAEXPAD@Z", zero<1>},
    {"?CancelDownload@CINet@@QAEXXZ", zero<0>},
    {"?DownloadInProgress@CINet@@QAE_NXZ", zero<0>},
    {"?RoomIPAddress@CINet@@QAEPADPAD@Z", text<1>},
    {"?RoomPort@CINet@@QAEHPAD@Z", zero<1>},
    {"?DownloadStarted@CINet@@QAE_NXZ", zero<0>},
    {"?UpdateAvailable@CINet@@QAE_NXZ", zero<0>},
    {"?GetFolderName@CGarageOnline@@QAEPADH@Z", text<1>},
    {"?GetFolderCount@CGarageOnline@@QAEHXZ", zero<0>},
    {"?GetFileName@CGarageOnline@@QAEPADH@Z", text<1>},
    {"?GetFileCount@CGarageOnline@@QAEHXZ", zero<0>},
    {"?GetFileRating@CGarageOnline@@QAEHH@Z", zero<1>},
    {"?GetContentID@CGarageOnline@@QAEHXZ", zero<0>},
    {"?Chat@CINet@@QAEJPAD@Z", fail<1>},
    {"?GetDriverList@CINet@@QAEXXZ", zero<0>},
    {"?ShowAllDrivers@CINet@@QAEX_N@Z", zero<1>},
    {"?GetFolderList@CGarageOnline@@QAE_NXZ", zero<0>},
    {"?Connect@CGarageOnline@@QAE_NXZ", zero<0>},
    {"?GetCurrentFolder@CGarageOnline@@QAEPADXZ", text<0>},
    {"?DownloadFile@CGarageOnline@@QAE_NPAD@Z", zero<1>},
    {"?LocalFileExists@CGarageOnline@@QAE_NPAD@Z", zero<1>},
    {"?FileExists@CGarageOnline@@QAE_NPAD@Z", zero<1>},
    {"?Rate@CGarageOnline@@QAE_NPAD0M0@Z", zero<4>},
    {"?GetRoomDrivingAssist@CINet@@QAE_NPADH@Z", zero<2>},
    {"?GetRoomMechFails@CINet@@QAEHPAD@Z", zero<1>},
    {"?GetRoomFlagRules@CINet@@QAEHPAD@Z", zero<1>},
    {"?GetRoomFuelUsage@CINet@@QAEHPAD@Z", zero<1>},
    {"?GetRoomTyreWear@CINet@@QAEHPAD@Z", zero<1>},
    {"?GetRoomCollisions@CINet@@QAE_NPAD@Z", zero<1>},
    {"?GetRoomWeather@CINet@@QAEHPAD@Z", zero<1>},
    {"?GetRoomDataRate@CINet@@QAEHPAD@Z", zero<1>},
    {"?GetRoomRaceLaps@CINet@@QAEJPAD@Z", fail<1>},
    {"?GetRoomRaceLength@CINet@@QAEJPAD@Z", fail<1>},
    {"?SetupsLogin@CINet@@QAEJPAD00_N@Z", fail<4>},
    {"?NewDriverChat@CINet@@QAE_NPAD@Z", zero<1>},
    {"?ChatTo@CINet@@QAEXPAD@Z", zero<1>},
    {"?CanChatTo@CINet@@QAE_NPAD@Z", zero<1>},
    {"?GetPendingChat@CINet@@QAEXXZ", zero<0>},
    {"?GetChatRoomMessage@CINet@@QAEXPAD@Z", zero<1>},
    {"?JoinChatRoom@CINet@@QAEJPAD@Z", fail<1>},
    {"?CreateChatRoom@CINet@@QAEJPAD00@Z", fail<3>},
    {"?RoomPassword@CINet@@QAE_NPAD@Z", zero<1>},
    {"?RoomStatus@CINet@@QAEHPAD@Z", zero<1>},
    {"?UpdateExecuteNow@CINet@@QAEX_N@Z", zero<1>},
    {"?JoinRoom@CINet@@QAEJPAD0@Z", fail<2>},
    {"?GetRoomSubscription@CINet@@QAE_NPAD@Z", zero<1>},
    {"?RoomIPAddress@CINet@@QAEPADPADH@Z", text<2>},
    {"?RoomIPCount@CINet@@QAEHPAD@Z", zero<1>},
    {"?GetChatRoomPassword@CINet@@QAEPADPAD@Z", text<1>},
    {"?GetNews@CINet@@QAE_NPADH@Z", zero<2>},
    {"?UpdateToExecute@CINet@@QAEPADXZ", text<0>},
    {"?PathToExecute@CINet@@QAEPADXZ", text<0>},
    {"?DownloadUpdate@CINet@@QAEXPAX0@Z", zero<2>},
    {"?UpdateExecuteNow@CINet@@QAE_NXZ", zero<0>},
    {"?GetFileList@CGarageOnline@@QAE_NPBD@Z", zero<1>},
    {"?SetFolder@CGarageOnline@@QAE_NPBD_N@Z", zero<2>},
    {"?GetFileDetails@CGarageOnline@@QAEHPAD@Z", zero<1>},
    {"?SetFTPFolder@CGarageOnline@@QAE_NPBD@Z", zero<1>},
    {"?CanUploadFile@CGarageOnline@@QAEHPAD0@Z", zero<2>},
    {"?UploadFile@CGarageOnline@@QAEHPAD00@Z", zero<3>},
    {"?AddTimeTrialInfo@CGarageOnline@@QAE_NPADPBD111MMMHHMHHHHHH@Z", zero<17>},
    {"?UpdateTimeTrialInfo@CGarageOnline@@QAE_NPADPBD111MMMHHMHHHHHH@Z", zero<17>},
    {"?DeleteRemoteFile@CGarageOnline@@QAE_NPAD@Z", zero<1>},
    {"?CanDeleteFile@CGarageOnline@@QAEHPAD0@Z", zero<2>},
    {"?RemoveTimeTrialInfo@CGarageOnline@@QAE_NPADPBD1@Z", zero<3>},
    {"?GetFileDetails@CGarageOnline@@QAE_NHPAD@Z", zero<2>},
    {"??0CNet@@QAE@PAX0@Z", self<2>},
    {"?AddRequestKey@CNet@@QAEXH@Z", zero<1>},
    {"?SortServerList@CNet@@QAEX_NH@Z", zero<2>},
    {"?QueryIPAddress@CNet@@QAE_NPADHH_N@Z", zero<4>},
    {"?QueryLAN@CNet@@QAE_NHH_N@Z", zero<3>},
    {"?GetServerData@CNet@@QAEPADHHPAD@Z", text<3>},
    {"?GetServerData@CNet@@QAEHHHH@Z", zero<3>},
    {"?GetPing@CNet@@QAEHPAD@Z", zero<1>},
    {"?OpenServerSocket@CNet@@QAE_NHH_N@Z", zero<3>},
    {"?AddServerData@CNet@@QAEXHPBDPAD@Z", zero<3>},
    {"?AddServerData@CNet@@QAEXHHPAD@Z", zero<3>},
    {"?GetServerCount@CNet@@QAEHXZ", zero<0>},
    {"?QueryActive@CNet@@QAE_NXZ", zero<0>},
    {"?StopQuery@CNet@@QAE_NXZ", zero<0>},
    {"?ClearServerList@CNet@@QAE_NXZ", zero<0>},
    {"?CloseServerSocket@CNet@@QAE_NXZ", zero<0>},
    {"??1CNet@@QAE@XZ", zero<0>},
    {"?SetNewsLanguage@CINet@@QAEXPAD@Z", zero<1>},
};

} // namespace

void register_gmotor_net() {
    for (const auto& f : kNet) reg_import("net.dll", f.name, f.fn);
}

} // namespace krt
