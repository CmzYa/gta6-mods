// AutoDrive.asi - 独立版自动驾驶
// 提取自 Kerosene (https://github.com/ACDevkit/Kerosene, MIT License) 的 src/autodrive.cpp
// 支持汽车 / 船 / 直升机 / 飞机 + 地图航点 + 2 种驾驶风格（Fast / Smart）+ 速度档位 + 面板
//
// 热键：
//   键盘 F1        开/关
//   键盘 F2        开/关面板（面板里调风格和速度：方向键 + Enter）
//   手柄 LB + 十字键下 = 开/关，上 = 面板（风格和速度在面板里调）
//
// 需要 ViceHook 0.10.0+，放在 mods 目录由 VODKA 加载

#define NOMINMAX
#include <windows.h>
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <fstream>
#include <chrono>
#include <cstdarg>
#include "main.h"
#include "natives.h"
#include "types.h"

namespace {

// ---------- 驾驶风格 ----------
// GTA V 的驾驶风格位：256 避开时下路肩，512 逆行，262144 走捷径，2097152 走关闭的节点，4194304 走导航网格
struct Style { const char* name; int flags; float aggression; bool road; bool gps; };
const Style kStyles[] = {
    {"Fast",  786468, 0.5f, true, true},    // 沿 GPS 路线，超车绕行、闯红灯
    {"Smart", 786468, 1.0f, true, false},   // 不走 GPS 路线，直接开向目标，AI 自己找路；前车挡路时变道超车
};
constexpr int kStyleCount = int(sizeof kStyles / sizeof *kStyles);
const int kSpeedSteps[] = {60, 90, 120, 150, 180, 200};
constexpr int kSpeedCount = int(sizeof kSpeedSteps / sizeof *kSpeedSteps);

constexpr float kArrive = 15.f;      // 到达判定：汽车/船离目标 15 米
constexpr float kArriveAir = 60.f;   // 飞机/直升机离目标 60 米算到达
constexpr int kPlaneMinKmh = 250;    // 飞机低于这个速度会失速
constexpr double kLandFor = 40.0;    // 直升机降落最多等这么久
constexpr float kSlowDown = 80.f;    // 最后一段减速
constexpr float kFrontGap = 18.f;     // 超车：前方至少这么远就开始准备
constexpr float kFollowSafe = 7.f;    // 跟车：至少留这么多米
constexpr float kFollowDecel = 5.5f;  // 跟车：按这个减速度估算刹车距离（m/s²）
constexpr float kBrakeDecel = 12.f;   // 强制刹车兜底用的减速度（m/s²）
constexpr double kSmartCheck = 0.1;   // Smart 风格检查间隔（秒）
constexpr int kSlowKmh = 40;
constexpr float kRetarget = 25.f;    // 航点移动超过 25 米就重新出发
constexpr float kSnapMax = 120.f;    // 道路节点离目标超过这个距离就不用
constexpr double kCheckEvery = 0.25;
constexpr double kGrace = 1.0;       // 启动后 1 秒内忽略驾驶按键
constexpr double kStuckAfter = 8.0;
constexpr double kReverseFor = 1.5;
constexpr double kQueueMax = 45.0;
constexpr int kMaxRetries = 5;
constexpr double kNoProgressFor = 45.0;
constexpr float kProgressStep = 25.f;
constexpr float kPastEnd = 40.f;
constexpr int kGpsRoute = 0x4000000;  // 让巡航任务沿地图 GPS 路线走
constexpr int kMissionGoto = 4, kMissionLand = 20;  // 载具任务类型：飞往坐标 / 降落

constexpr uint64_t kClosestNode = 0x34DBCCABDC3002B3ull;
constexpr uint64_t kDriverAbility = 0xFBD03A3C4E6A0057ull;
constexpr uint64_t kDriverAggression = 0x35EFB1C358CE09F7ull;
constexpr uint64_t kWander = 0x62CC82FFB7FEBD6Aull;
constexpr uint64_t kBoatMission = 0xED8319C0EA379FECull;
constexpr uint64_t kHeliMission = 0x785D414B252FD61Eull;
constexpr uint64_t kPlaneMission = 0xAB17C477DC8FC32Eull;
constexpr uint64_t kEntityModel = 0x6DEF2C9A2589560Cull;  // 返回 64 位模型键
constexpr uint64_t kBoatCheck = 0xA48BC4EA86630383ull;

// 手柄按钮位（XInput）
constexpr WORD kPadLB = 0x0100;
constexpr WORD kPadDpadUp = 0x0001;
constexpr WORD kPadDpadDown = 0x0002;
constexpr WORD kPadDpadLeft = 0x0004;
constexpr WORD kPadDpadRight = 0x0008;

enum class Kind { Car, Boat, Heli, Plane };  // 当前开的载具类型
enum class Phase { Off, Driving, Reversing, Stopping, Landing };

Phase g_phase = Phase::Off;
Kind g_kind = Kind::Car;
int g_speedIdx = 2;  // 默认 120 km/h
int g_style = 0;     // 默认 Fast
bool g_slow = false;
Vehicle g_car{};
Vector3 g_wp{}, g_dest{};
double g_next = 0, g_since = 0, g_stillSince = -1, g_phaseUntil = 0;
int g_retries = 0;
bool g_gpsOff = false, g_offRoadOff = false;
int g_stuckTimes = 0;
double g_restyleAt = 0;
float g_closest = 0, g_progressRef = 0;
double g_noProgress = 0, g_progressAt = 0;
double g_queueSince = -1;     // 顶前车开始计时
double g_overtakeUntil = 0;   // 临时超车任务超时时间
double g_overtakeReady = 0;   // 超车变道后最早可恢复原任务的时间
int g_overtakeSide = 1;       // 超车方向交替：1 右，-1 左
Vehicle g_overtakeCar{};      // 正在超的那辆前车
double g_lastCheck = 0;       // 上次检查时间，用来算帧间隔
bool g_following = false;     // 已按跟车距离降速
double g_uturnUntil = 0;      // 掉头任务超时时间
double g_uturnReady = 0;      // 掉头后最早可恢复原任务的时间
double g_behindSince = -1;    // 目标在车后方开始计时
double g_uturnCooldown = 0;   // 掉头后冷却，防止马上又触发
int g_uturnSide = 1;          // 掉头方向交替：1 右，-1 左
int g_uturnCount = 0;         // 本次出发已经掉头几次
bool g_panelOpen = false;     // 面板是否打开（F2 / 手柄 LB+十字键上）
int g_menuRow = 0;            // 面板当前选中的行（0 开关 1 风格 2 速度）

// ---------- 工具 ----------
double nowSec() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// 取本 DLL 所在目录，日志和 ini 都放这里
std::wstring moduleDir() {
    static std::wstring dir;
    if (!dir.empty()) return dir;
    wchar_t path[MAX_PATH]{};
    HMODULE hm = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&moduleDir), &hm);
    GetModuleFileNameW(hm, path, MAX_PATH);
    std::wstring s = path;
    size_t p = s.find_last_of(L"\\/");
    dir = (p == std::wstring::npos) ? L"" : s.substr(0, p + 1);
    return dir;
}

void log(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::ofstream f(moduleDir() + L"AutoDrive.log", std::ios::app);
    if (f) {
        SYSTEMTIME t{};
        GetLocalTime(&t);
        char line[640];
        snprintf(line, sizeof line, "[%02d:%02d:%02d] %s\n", t.wHour, t.wMinute, t.wSecond, buf);
        f << line;
    }
}

void notify(const char* utf8) {
    showNotification(utf8);
}

// ---------- 配置 ----------
void loadSettings() {
    static bool loaded = false;
    if (loaded) return;
    loaded = true;
    std::ifstream f(moduleDir() + L"AutoDrive.ini");
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        auto trim = [](std::string& s) {
            while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.erase(s.begin());
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
        };
        trim(k);
        trim(v);
        if (k == "speed_kmh") {
            int kmh = atoi(v.c_str());
            int best = 0;
            for (int i = 1; i < kSpeedCount; ++i)
                if (std::abs(kSpeedSteps[i] - kmh) < std::abs(kSpeedSteps[best] - kmh)) best = i;
            g_speedIdx = best;
        } else if (k == "style") {
            int s = atoi(v.c_str());
            g_style = std::max(0, std::min(kStyleCount - 1, s));
        }
    }
}

void saveSettings() {
    std::ofstream f(moduleDir() + L"AutoDrive.ini", std::ios::trunc);
    if (f) {
        f << "speed_kmh=" << kSpeedSteps[g_speedIdx] << "\n";
        f << "style=" << g_style << "\n";
    }
}

const Style& style() { return kStyles[std::max(0, std::min(g_style, kStyleCount - 1))]; }

// ---------- 实体与距离 ----------
Ped me() { return PLAYER::PLAYER_PED_ID(); }
Vehicle vehicle() { return PED::GET_VEHICLE_PED_IS_USING(me(), FALSE); }
bool exists(const Entity& e) { return e.valid() && ENTITY::DOES_ENTITY_EXIST(e); }
Vector3 coords(const Entity& e) { return ENTITY::GET_ENTITY_COORDS(e, FALSE); }
Vector3 vec(float x, float y, float z) { return Vector3{x, y, z, 0.f}; }
Vector3 offset(const Entity& e, float x, float y, float z) {
    return ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(e, vec(x, y, z));
}
float dist(Vector3 a, Vector3 b) {
    float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}
float flatDist(Vector3 a, Vector3 b) {
    float dx = a.x - b.x, dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}

bool nativeOk(uint64_t nid) {
    static std::vector<std::pair<uint64_t, bool>> cache;
    for (const auto& c : cache)
        if (c.first == nid) return c.second;
    bool ok = nativeExists(nid) != FALSE;
    cache.emplace_back(nid, ok);
    return ok;
}

bool driving(const Ped& ped, const Vehicle& v) {
    return exists(v) && VEHICLE::GET_PED_IN_VEHICLE_SEAT(v, -1) == ped;
}

bool waypointNow(Vector3* out) {
    if (!HUD::IS_WAYPOINT_ACTIVE()) return false;
    *out = MAP::_GET_WAYPOINT_COORDS();
    return std::isfinite(out->x) && std::isfinite(out->y);
}

// 载具的 64 位模型键（SDK 的 GET_ENTITY_MODEL 只取 32 位，这里直接调 64 位版本）
uint64_t modelOf(const Vehicle& v) { return vh::invoke<uint64_t>(kEntityModel, v); }

template <size_t N>
bool inList(const uint64_t (&list)[N], uint64_t key) {
    return std::find(list, list + N, key) != list + N;
}

// 载具类型：游戏只有判断船的 native，直升机和飞机按模型键认
Kind kindOf(const Vehicle& v) {
    static const uint64_t kHelis[] = {
        0x964E35F77D2E6F77ull,  // buzzard
        0x7261F9EAA39B720Eull,  // maverick
        0xA71A14DE62ABC578ull,  // seasparrow
        0x1B71D2901009EB57ull,  // supervolito
        0x82DB2B6C2C21A79Aull,  // swift
        0xD1AC77F0E14DBC67ull,  // volatus
        0x8BE72B3190F3264Eull,  // valkyrie
    };
    static const uint64_t kPlanes[] = {
        0xA10BB1F7EDA7D841ull,  // 216cstreamer
        0xAFBE251620DAF34Dull,  // dodo
        0xA44599A225B944EEull,  // duster
        0x01707A893E970344ull,  // duster2
        0xA63BAA8E11CBBCFFull,  // dzy200
        0x82626DC593D0A997ull,  // dzy80
        0x719E595BD68E4625ull,  // jet
        0xC4B9356855245200ull,  // jet2
        0xF9C61F0E90752BEDull,  // mallard
        0x67A1CBFE0ADDFD54ull,  // mammatus
        0xE083106878133705ull,  // nimbus
        0xA12D0ADFB58E0BC1ull,  // shamal
    };
    const uint64_t key = modelOf(v);
    if (inList(kHelis, key)) return Kind::Heli;
    if (inList(kPlanes, key)) return Kind::Plane;
    if (nativeOk(kBoatCheck) && vh::invoke<BOOL>(kBoatCheck, key)) return Kind::Boat;
    return Kind::Car;
}

const char* kindName(Kind k) {
    switch (k) {
        case Kind::Boat: return "Boat";
        case Kind::Heli: return "Helicopter";
        case Kind::Plane: return "Plane";
        default: return "Car";
    }
}

bool air() { return g_kind == Kind::Heli || g_kind == Kind::Plane; }

// 目标最近的道路节点（驾驶任务只能走道路；航点高度常为 0，所以用车高再探一次）
Vector3 roadNear(const Vector3& wp, float carZ) {
    if (!nativeOk(kClosestNode)) return wp;
    Vector3 best = wp;
    float bestD = kSnapMax;
    for (float z : {wp.z, carZ}) {
        alignas(16) float pos[8] = {};
        alignas(16) float hdg[4] = {};
        const Vector3 probe = vec(wp.x, wp.y, z);
        if (!PATHFIND::GET_CLOSEST_VEHICLE_NODE_WITH_HEADING(probe, reinterpret_cast<Any>(pos), reinterpret_cast<Any>(hdg), 1, 3.0f, FALSE))
            continue;
        if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) continue;
        const Vector3 node = vec(pos[0], pos[1], pos[2]);
        const float d = flatDist(node, wp);
        if (d < bestD) bestD = d, best = node;
    }
    return best;
}

float cruise() {
    int kmh = g_slow ? std::min(kSpeedSteps[g_speedIdx], kSlowKmh) : kSpeedSteps[g_speedIdx];
    if (g_kind == Kind::Plane) kmh = std::max(kmh, kPlaneMinKmh);
    return float(kmh) / 3.6f;
}

float arriveAt() { return air() ? kArriveAir : kArrive; }

bool roadNow() { return style().road || g_offRoadOff; }
const Style& driveStyle() { return g_offRoadOff ? kStyles[0] : style(); }
bool gpsRoute() { return g_kind == Kind::Car && style().gps && roadNow() && !g_gpsOff && nativeOk(kWander); }

void giveTask(const Ped& ped, const Vehicle& v) {
    const Style& s = driveStyle();
    const float speed = cruise();
    const Vector3 zero{};
    if (nativeOk(kDriverAbility)) PED::SET_DRIVER_ABILITY(ped, 1.0f);
    if (nativeOk(kDriverAggression)) PED::SET_DRIVER_AGGRESSIVENESS(ped, s.aggression);
    if (g_kind == Kind::Boat || air()) VEHICLE::SET_VEHICLE_ENGINE_ON(v, TRUE, TRUE, FALSE);
    if (g_kind == Kind::Boat) {
        TASK::TASK_BOAT_MISSION(ped, v, Entity{}, Entity{}, g_dest, kMissionGoto, speed, Hash(s.flags), arriveAt() * 0.5f, 0);
    } else if (g_kind == Kind::Heli) {
        // 直升机：飞往坐标，最低高度 40、最高 150
        TASK::TASK_HELI_MISSION(ped, v, Entity{}, Entity{}, g_dest, kMissionGoto, speed, 20.f, -1.f, 150, 40.f, 0, zero, zero);
    } else if (g_kind == Kind::Plane) {
        // 飞机：飞到目标上空 150 米
        TASK::TASK_PLANE_MISSION(ped, v, Entity{}, Entity{}, vec(g_dest.x, g_dest.y, g_dest.z + 150.f), kMissionGoto, speed, 50.f,
                                 -1.f, 300, zero, zero);
    } else if (gpsRoute()) {
        // 沿地图 GPS 路线走：巡航任务 + GPS 标志
        const int flags = s.flags | kGpsRoute;
        TASK::TASK_VEHICLE_DRIVE_WANDER(ped, v, speed, Hash(flags), TRUE);
        TASK::SET_DRIVE_TASK_DRIVING_STYLE(ped, Hash(flags));
        TASK::SET_DRIVE_TASK_CRUISE_SPEED(ped, speed);
        TASK::SET_DRIVE_TASK_MAX_CRUISE_SPEED(ped, speed);
        log("Car along GPS route to %.0f, %.0f at %.0f km/h, style %s (%d|GPS)", g_wp.x, g_wp.y, speed * 3.6f, s.name, s.flags);
        return;
    } else {
        TASK::TASK_VEHICLE_DRIVE_TO_COORD(ped, v, g_dest, speed, 1, 0, s.flags, kArrive * 0.5f, -1.f);
        TASK::SET_DRIVE_TASK_DRIVING_STYLE(ped, Hash(s.flags));
        TASK::SET_DRIVE_TASK_CRUISE_SPEED(ped, speed);
    }
    log("%s to %.0f, %.0f, %.0f (target %.0f, %.0f) at %.0f km/h, style %s (%d)", kindName(g_kind), g_dest.x, g_dest.y, g_dest.z,
        g_wp.x, g_wp.y, speed * 3.6f, s.name, s.flags);
}

void setTarget(const Vector3& wp, const Vector3& carAt) {
    g_wp = wp;
    g_offRoadOff = false;
    g_stuckTimes = 0;
    g_uturnUntil = 0;
    g_uturnReady = 0;
    g_behindSince = -1;
    g_uturnCount = 0;
    g_overtakeCar = Vehicle{};
    g_dest = g_kind == Kind::Car && roadNow() ? roadNear(wp, carAt.z) : wp;
    g_slow = false;
    g_gpsOff = false;
    g_closest = g_progressRef = std::min(flatDist(carAt, g_dest), flatDist(carAt, wp));
    g_noProgress = 0, g_progressAt = 0;
}

// GPS 路线或 Off-Road 直线没让车更近：返回 true 表示需要回退到道路节点
bool lostWay(double now, float left, float speed) {
    const double dt = g_progressAt > 0 ? std::min(now - g_progressAt, 1.0) : 0.0;
    g_progressAt = now;
    g_closest = std::min(g_closest, left);
    if (left < g_progressRef - kProgressStep) g_progressRef = left, g_noProgress = 0;
    else if (speed >= 3.f) g_noProgress += dt;
    if (g_noProgress >= kNoProgressFor) {
        log("%.0f s driving without getting closer (%.0f m left, %.0f m at best)", g_noProgress, left, g_closest);
        return true;
    }
    if (g_closest < kSlowDown && left > g_closest + kPastEnd) {
        log("driving away again near the end (%.0f m left, %.0f m at best)", left, g_closest);
        return true;
    }
    return false;
}

void byRoad(const Ped& ped, const Vehicle& v, const Vector3& at, const char* why, bool task) {
    g_offRoadOff = true;
    g_dest = roadNear(g_wp, at.z);
    g_closest = g_progressRef = std::min(flatDist(at, g_dest), flatDist(at, g_wp));
    g_noProgress = 0, g_progressAt = 0, g_stuckTimes = 0;
    log("Off-Road %s: by road for the rest of the way", why);
    if (task) giveTask(ped, v);
    notify("Auto Drive: 越野走不通，改走公路");
}

void end(const char* why) {
    if (g_phase == Phase::Off) return;
    g_phase = Phase::Off;
    g_restyleAt = 0;
    g_queueSince = -1;
    g_overtakeUntil = 0;
    g_overtakeReady = 0;
    g_overtakeCar = Vehicle{};
    g_following = false;
    g_uturnUntil = 0;
    g_uturnReady = 0;
    g_behindSince = -1;
    g_uturnCooldown = 0;
    const Ped ped = me();
    if (exists(ped)) TASK::CLEAR_PED_TASKS(ped, FALSE, FALSE);
    g_car = Vehicle{};
    if (why && *why) notify(why);
}

// 某点 4.5 米内最近的别的车，没有则返回空
Entity vehicleNearEntity(const Vector3& p, Vehicle self) {
    const Entity e = VEHICLE::GET_CLOSEST_VEHICLE(p, 4.5f, 0, 70);
    return (exists(e) && e != self) ? e : Entity{};
}

// 某点 4.5 米内有没有别的车
bool vehicleNear(const Vector3& p, Vehicle self) {
    return vehicleNearEntity(p, self).valid();
}

// 正前方同车道最近的车，gap 返回沿车头方向的距离（米）；没有则返回空
Entity frontVehicle(Vehicle v, float* gap) {
    const Vector3 fwd = ENTITY::GET_ENTITY_FORWARD_VECTOR(v);
    const Vector3 at = coords(v);
    Entity best{};
    float bestGap = 1e9f;
    for (float d : {8.f, 16.f, 24.f, 32.f}) {  // 分多段探测，避免旁边车道的车挡住更远的前车
        const Vector3 probe = vec(at.x + fwd.x * d, at.y + fwd.y * d, at.z);
        const Entity e = VEHICLE::GET_CLOSEST_VEHICLE(probe, 5.f, 0, 70);
        if (!exists(e) || e == v) continue;
        const Vector3 p = coords(e);
        const float dx = p.x - at.x, dy = p.y - at.y;
        const float fwdDist = dx * fwd.x + dy * fwd.y;
        const float sideDist = std::abs(dx * fwd.y - dy * fwd.x);
        if (fwdDist < 0.5f || sideDist > 3.2f) continue;  // 不在正前方同车道
        if (fwdDist < bestGap) bestGap = fwdDist, best = e;
    }
    if (!best.valid()) return Entity{};
    if (gap) *gap = bestGap;
    return best;
}

// 前车后面是否拖着挂车（拖车实体挂在前车后面）
bool hasTrailer(const Vehicle& front) {
    for (float back : {5.f, 10.f}) {
        const Entity e = VEHICLE::GET_CLOSEST_VEHICLE(offset(front, 0.f, -back, 0.f), 4.f, 0, 70);
        if (exists(e) && e != front && ENTITY::GET_ENTITY_ATTACHED_TO(e) == front) return true;
    }
    return false;
}

// 按距离算安全跟车速度（米/秒）：保证能在安全车距前刹到前车速度
float followSpeed(float gap, float frontSpeed) {
    const float safe = gap - kFollowSafe;
    if (safe <= 0.f) return 0.f;
    return frontSpeed + std::sqrt(2.f * kFollowDecel * safe);
}

// 玩家自己在操作：WASD/方向键/空格，或手柄左摇杆/扳机
bool driveKeyDown() {
    static const int keys[] = {'W', 'A', 'S', 'D', VK_SPACE, VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT};
    for (int k : keys)
        if (GetAsyncKeyState(k) & 0x8000) return true;
    VhPad pad{};
    if (getPadState(&pad)) {
        constexpr int kStick = 16000, kTrigger = 60;
        if (std::abs(int(pad.thumbLX)) > kStick || std::abs(int(pad.thumbLY)) > kStick ||
            pad.leftTrigger > kTrigger || pad.rightTrigger > kTrigger)
            return true;
    }
    return false;
}

bool active() { return g_phase != Phase::Off; }

// 到达：直升机降落，飞机直接交还控制，汽车/船松手滑行停下
void arrive(const Ped& ped, const Vehicle& v, double now) {
    if (g_kind == Kind::Heli) {
        TASK::TASK_HELI_MISSION(ped, v, Entity{}, Entity{}, g_dest, kMissionLand, 10.f, 10.f, -1.f, 0, 0.f, 0, Vector3{}, Vector3{});
        g_phase = Phase::Landing;
        g_phaseUntil = now + kLandFor;
        notify("Auto Drive: 准备降落");
        return;
    }
    if (g_kind == Kind::Plane) return end("Auto Drive: 到了，飞机交给你");
    TASK::CLEAR_PED_TASKS(ped, FALSE, FALSE);
    g_phase = Phase::Stopping;
    g_phaseUntil = now + 4.0;
}

void begin(const Vector3& to) {
    loadSettings();
    const Ped ped = me();
    const Vehicle v = vehicle();
    if (!v.valid() || !driving(ped, v)) return notify("先坐进驾驶座");
    g_kind = kindOf(v);
    if (g_kind == Kind::Boat && !nativeOk(kBoatMission)) return notify("这个游戏版本没有船只任务的 native");
    if (g_kind == Kind::Heli && !nativeOk(kHeliMission)) return notify("这个游戏版本没有直升机任务的 native");
    if (g_kind == Kind::Plane && !nativeOk(kPlaneMission)) return notify("这个游戏版本没有飞机任务的 native");
    if (g_kind == Kind::Car && !nativeOk(kWander)) return notify("这个游戏版本没有所需的 native");
    const Vector3 at = coords(v);
    if (flatDist(at, to) < arriveAt()) return notify("你已经到了");
    if (active()) TASK::CLEAR_PED_TASKS(ped, FALSE, FALSE);
    setTarget(to, at);
    g_car = v;
    g_phase = Phase::Driving;
    g_since = nowSec();
    g_next = 0;
    g_stillSince = -1;
    g_retries = 0;
    g_overtakeUntil = 0;
    g_overtakeReady = 0;
    g_overtakeCar = Vehicle{};
    g_following = false;
    g_queueSince = -1;
    g_uturnUntil = 0;
    g_uturnReady = 0;
    g_behindSince = -1;
    g_uturnCooldown = 0;
    g_uturnCount = 0;
    g_lastCheck = 0;
    giveTask(ped, v);
    char buf[256];
    snprintf(buf, sizeof buf, "Auto Drive: 出发 (%s, %d km/h, %.1f km, %s)。按方向键或 F3 接管", kindName(g_kind),
             int(cruise() * 3.6f + 0.5f), flatDist(at, g_dest) / 1000.f, kStyles[g_style].name);
    notify(buf);
}

void start() {
    Vector3 wp;
    if (!waypointNow(&wp)) return notify("先在地图上设一个航点");
    begin(wp);
}

void stop() { end("Auto Drive 已停止"); }

void toggle() {
    if (active()) stop();
    else start();
}

void applyChange(bool styleChanged) {
    saveSettings();
    if (g_phase != Phase::Driving && g_phase != Phase::Reversing) return;
    const Ped ped = me();
    const Vehicle v = vehicle();
    if (!exists(ped) || !driving(ped, v)) return;
    if (styleChanged) {
        g_restyleAt = nowSec() + 0.5;
        return;
    }
    if (g_phase != Phase::Driving) return;
    if (g_kind == Kind::Car) TASK::SET_DRIVE_TASK_CRUISE_SPEED(ped, cruise());
    else giveTask(ped, v);  // 船和飞行器重给任务才能改速度
}

void cycleStyle() {
    g_style = (g_style + 1) % kStyleCount;
    g_overtakeUntil = 0;
    g_overtakeReady = 0;
    g_overtakeCar = Vehicle{};
    g_following = false;
    g_queueSince = -1;
    g_uturnUntil = 0;
    g_uturnReady = 0;
    g_behindSince = -1;
    g_uturnCooldown = 0;
    char buf[128];
    snprintf(buf, sizeof buf, "Auto Drive 风格: %s", kStyles[g_style].name);
    notify(buf);
    log("style -> %s", kStyles[g_style].name);
    applyChange(true);
}

void cycleSpeed() {
    g_speedIdx = (g_speedIdx + 1) % kSpeedCount;
    char buf[128];
    snprintf(buf, sizeof buf, "Auto Drive 速度: %d km/h", kSpeedSteps[g_speedIdx]);
    notify(buf);
    log("speed -> %d km/h", kSpeedSteps[g_speedIdx]);
    applyChange(false);
}

bool keyEdge(int vk, bool& prev) {
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool edge = down && !prev;
    prev = down;
    return edge;
}

void driveTick() {
    loadSettings();

    // 热键：键盘 F1 开关、F2 面板（风格和速度在面板里调）
    static bool f1 = false, f2 = false;
    if (keyEdge(VK_F1, f1)) toggle();
    if (keyEdge(VK_F2, f2)) {
        g_panelOpen = !g_panelOpen;
        notify(g_panelOpen ? "Auto Drive 面板打开" : "Auto Drive 面板关闭");
        log("panel: %s", g_panelOpen ? "open" : "closed");
    }

    // 热键：手柄 LB + 十字键下=开关，上=面板（风格和速度在面板里调）
    static WORD prevPad = 0;
    VhPad pad{};
    const WORD curPad = getPadState(&pad) ? pad.buttons : 0;
    auto combo = [&](WORD bits) { return (curPad & bits) == bits && (prevPad & bits) != bits; };
    if (combo(kPadLB | kPadDpadDown)) toggle();
    if (combo(kPadLB | kPadDpadUp)) {
        g_panelOpen = !g_panelOpen;
        notify(g_panelOpen ? "Auto Drive 面板打开" : "Auto Drive 面板关闭");
        log("panel: %s", g_panelOpen ? "open" : "closed");
    }
    prevPad = curPad;

    if (g_phase == Phase::Off) return;
    const double now = nowSec();
    const float dt = float(std::min(now - g_lastCheck, 0.5));  // 帧间隔，用于按减速度刹车
    g_lastCheck = now;
    // 玩家一碰方向键就交还控制权
    if (now - g_since > kGrace && driveKeyDown()) return end("Auto Drive 关闭：你自己开");
    if (now < g_next) return;
    double step = 0.1;
    if (g_phase == Phase::Driving || g_phase == Phase::Landing) step = kCheckEvery;
    if (g_kind == Kind::Car && g_style == 1 && g_phase == Phase::Driving) step = kSmartCheck;  // Smart 查得更勤
    g_next = now + step;

    const Ped ped = me();
    if (!exists(ped) || PED::IS_PED_DEAD_OR_DYING(ped, TRUE)) return end("");
    const Vehicle v = vehicle();
    if (v != g_car || !driving(ped, v)) return end("Auto Drive 关闭：你离开了驾驶座");
    const float speed = ENTITY::GET_ENTITY_SPEED(v);

    if (g_phase == Phase::Stopping) {  // 到终点滑行停车
        if (speed < 1.0f || now > g_phaseUntil) {
            VEHICLE::SET_VEHICLE_FORWARD_SPEED(v, 0.f, FALSE);
            return end("Auto Drive: 你到了");
        }
        VEHICLE::SET_VEHICLE_FORWARD_SPEED(v, speed * 0.75f, FALSE);
        return;
    }
    if (g_phase == Phase::Landing) {  // 直升机降落
        if ((ENTITY::GET_ENTITY_HEIGHT_ABOVE_GROUND(v, TRUE) < 2.f && speed < 1.f) || now > g_phaseUntil)
            return end("Auto Drive: 你到了");
        return;
    }

    const bool resuming = g_phase == Phase::Reversing;
    if (resuming) {  // 卡住后倒车
        if (now < g_phaseUntil && !vehicleNear(offset(v, 0.f, -5.5f, 0.f), v)) {
            VEHICLE::SET_VEHICLE_FORWARD_SPEED(v, -4.f, FALSE);
            return;
        }
        VEHICLE::SET_VEHICLE_FORWARD_SPEED(v, 0.f, FALSE);
        g_phase = Phase::Driving;
        g_stillSince = -1;
    }
    if (g_restyleAt > 0 && now >= g_restyleAt) {  // 行驶中换风格：重设目标后重新给任务
        g_restyleAt = 0;
        g_stillSince = -1;
        setTarget(g_wp, coords(v));
        return giveTask(ped, v);
    }

    const Vector3 at = coords(v);
    Vector3 wp;
    if (!waypointNow(&wp)) {
        // 到达时游戏会清掉航点：靠近终点算到达
        if (std::min(flatDist(at, g_dest), flatDist(at, g_wp)) < kSlowDown) return arrive(ped, v, now);
        return end("Auto Drive 关闭：航点被移除了");
    }
    if (flatDist(wp, g_wp) > kRetarget) {  // 航点换了地方
        setTarget(wp, at);
        g_retries = 0;
        g_stillSince = -1;
        giveTask(ped, v);
        notify("Auto Drive: 新航点");
        return;
    }

    const float left = std::min(flatDist(at, g_dest), flatDist(at, g_wp));
    if (left < arriveAt()) return arrive(ped, v, now);
    const bool offRoad = g_kind == Kind::Car && !roadNow();
    if ((gpsRoute() || offRoad) && lostWay(now, left, speed)) {
        g_stillSince = -1;
        if (offRoad) return byRoad(ped, v, at, "isn't getting closer", true);
        g_gpsOff = true;
        log("the GPS route isn't taking it closer: to the road node instead");
        giveTask(ped, v);
        return notify("Auto Drive: 这里没有 GPS 路线，改开往航点旁的道路");
    }
    if (!air() && !g_slow && left < kSlowDown && kSpeedSteps[g_speedIdx] > kSlowKmh) {  // 最后一段减速
        g_slow = true;
        TASK::SET_DRIVE_TASK_CRUISE_SPEED(ped, cruise());
    }
    if (resuming) return giveTask(ped, v);

    // 开过了、目标在车后方：先掉头，别绕远路（仅汽车）
    if (g_kind == Kind::Car) {
        const Vector3 fwd = ENTITY::GET_ENTITY_FORWARD_VECTOR(v);
        const Vector3 to = vec(g_dest.x - at.x, g_dest.y - at.y, 0.f);
        const float len = std::sqrt(to.x * to.x + to.y * to.y);
        const float dot = len > 0.1f ? (to.x * fwd.x + to.y * fwd.y) / len : 0.f;
        if (g_uturnUntil > 0) {
            // 掉头中：目标转回前方或超时后恢复原任务
            if (now >= g_uturnUntil || (now >= g_uturnReady && dot > 0.25f)) {
                g_uturnUntil = 0;
                g_behindSince = -1;
                g_uturnCooldown = now + 1.5;
                return giveTask(ped, v);
            }
        } else if (len > 25.f && dot < -0.2f && now >= g_uturnCooldown && g_uturnCount < 2) {
            if (g_behindSince < 0) g_behindSince = now;
            if (now - g_behindSince > 1.0) {
                g_behindSince = -1;
                g_uturnCount++;
                g_uturnSide = -g_uturnSide;
                const Vector3 turnTarget = offset(v, g_uturnSide * 8.f, -16.f, 0.f);
                TASK::TASK_VEHICLE_DRIVE_TO_COORD(ped, v, turnTarget, 8.f, 1, 0, kStyles[1].flags, 6.f, -1.f);
                TASK::SET_DRIVE_TASK_DRIVING_STYLE(ped, Hash(kStyles[1].flags));
                TASK::SET_DRIVE_TASK_CRUISE_SPEED(ped, 8.f);
                g_uturnUntil = now + 6.0;
                g_uturnReady = now + 1.0;
                log("u-turn: side %d, target %.0f, %.0f (%.0f m away, behind)", g_uturnSide, turnTarget.x, turnTarget.y, len);
                return;
            }
        } else {
            g_behindSince = -1;
        }
    }
    const bool uturning = g_uturnUntil > 0;

    // Smart 风格（仅汽车）：按距离跟车减速，前车在动就提前变道超过去
    if (g_kind == Kind::Car && g_style == 1 && !uturning) {
        float gap = 0.f;
        const Entity front = frontVehicle(v, &gap);
        const float frontSpeed = front.valid() ? ENTITY::GET_ENTITY_SPEED(front) : 0.f;

        if (g_overtakeUntil > 0) {  // 超车中
            // 原目标车还在正前方同车道，说明还没超过去
            const bool stillBehind = exists(g_overtakeCar) && front.valid() && front == g_overtakeCar && gap < 14.f;
            // 超车道前方有更慢的车挡路：提前放弃超车
            const bool laneBlocked = now >= g_overtakeReady && front.valid() && front != g_overtakeCar && gap < 15.f &&
                                     frontSpeed < speed - 1.5f;
            if (now >= g_overtakeUntil || laneBlocked ||
                (now >= g_overtakeReady && !stillBehind && (!front.valid() || gap > 16.f))) {
                g_overtakeUntil = 0;
                g_overtakeReady = 0;
                g_overtakeCar = Vehicle{};
                g_following = false;
                g_queueSince = -1;
                return giveTask(ped, v);
            }
            // 超车途中超车道前方有车：压一下速度防追尾
            if (now >= g_overtakeReady && front.valid() && gap < 20.f) {
                const float limit = std::min(cruise(), followSpeed(gap, frontSpeed));
                if (limit < cruise() - 0.5f) {
                    TASK::SET_DRIVE_TASK_CRUISE_SPEED(ped, limit);
                    if (gap < 14.f && speed > limit + 2.f)
                        VEHICLE::SET_VEHICLE_FORWARD_SPEED(v, std::max(limit, speed - kBrakeDecel * dt), FALSE);
                }
            }
        } else {
            const bool trailer = front.valid() && hasTrailer(front);
            const float realGap = gap - (trailer ? 5.f : 0.f);  // 有拖车再留一段余量

            // 前车在动、距离够近、我们没比它慢：超车；静止等红灯的车只跟车减速，不超
            const bool moving = front.valid() && frontSpeed >= 2.f;
            // 相对速度越快越早开始变道，避免贴上去再打方向
            const float triggerGap = std::min(30.f, std::max(kFrontGap, (speed - frontSpeed) * 1.5f));
            const bool blocked = moving && realGap < triggerGap && speed > frontSpeed - 0.5f;
            if (blocked) {
                if (g_queueSince < 0) g_queueSince = now;
                const bool urgent = realGap < 10.f;  // 已经跟得比较近，不再等
                if (urgent || now - g_queueSince > 0.4) {
                    // 目标侧车道：侧后方和侧前方都要空，被占就换另一边
                    auto sideBlocked = [&](int s) {
                        return vehicleNear(offset(v, s * 4.5f, -6.f, 0.f), v) || vehicleNear(offset(v, s * 4.5f, 5.f, 0.f), v) ||
                               vehicleNear(offset(v, s * 4.5f, 14.f, 0.f), v) || vehicleNear(offset(v, s * 4.5f, 24.f, 0.f), v);
                    };
                    int side = -g_overtakeSide;
                    if (sideBlocked(side)) side = -side;
                    if (!sideBlocked(side)) {
                        g_queueSince = -1;
                        g_following = false;
                        g_overtakeSide = side;
                        g_overtakeCar = front;
                        const float fast = cruise();  // 巡航已经比 NPC 快，超车不再额外提速
                        const float shift = trailer ? 6.5f : 4.5f;  // 一个车道的宽度，有拖车多让一点
                        const float ahead = std::max(24.f, std::min(42.f, speed * 1.3f));
                        const Vector3 sideTarget = offset(v, g_overtakeSide * shift, ahead, 0.f);
                        const int oflags = kStyles[1].flags | 256;  // 超车时允许避开时下路肩
                        TASK::TASK_VEHICLE_DRIVE_TO_COORD(ped, v, sideTarget, fast, 1, 0, oflags, kArrive * 0.5f, -1.f);
                        TASK::SET_DRIVE_TASK_DRIVING_STYLE(ped, Hash(oflags));
                        TASK::SET_DRIVE_TASK_CRUISE_SPEED(ped, fast);
                        g_overtakeUntil = now + 5.0;
                        g_overtakeReady = now + 2.0;
                        log("overtake: side %d, gap %.1f m%s (front %.0f km/h, overtake %.0f km/h) at %.0f, %.0f", g_overtakeSide,
                            gap, trailer ? " +trailer" : "", frontSpeed * 3.6f, fast * 3.6f, sideTarget.x, sideTarget.y);
                    }
                }
            } else {
                g_queueSince = -1;
            }

            // 没在超车：按距离限制巡航速度，前车停着就慢慢刹停，不撞上去
            if (g_overtakeUntil == 0) {
                const float limit = front.valid() ? std::min(cruise(), followSpeed(std::max(0.f, realGap), frontSpeed)) : cruise();
                if (limit < cruise() - 0.5f) {
                    g_following = true;
                    TASK::SET_DRIVE_TASK_CRUISE_SPEED(ped, limit);
                    // 距离近、速度还明显偏快：按减速度压车速兜底
                    if (realGap < 16.f && speed > limit + 2.f)
                        VEHICLE::SET_VEHICLE_FORWARD_SPEED(v, std::max(limit, speed - kBrakeDecel * dt), FALSE);
                } else if (g_following) {
                    g_following = false;
                    TASK::SET_DRIVE_TASK_CRUISE_SPEED(ped, cruise());
                }
            }
        }
    }

    // 静止检测：前面有车算排队不算卡住；真卡住就倒车再试（飞行器只会重新给任务）
    if (speed < 0.5f) {
        float stillGap = 0.f;
        const bool ahead = !air() && frontVehicle(v, &stillGap).valid() && stillGap < 16.f;
        if (g_stillSince < 0 || (ahead && now - g_stillSince < kQueueMax)) {
            if (g_stillSince < 0) g_stillSince = now;
            if (ahead) return;
        }
        const double wait = air() ? kStuckAfter * 2 : ahead ? kQueueMax : kStuckAfter;
        if (now - g_stillSince > wait) {
            if (++g_retries > kMaxRetries) return end("Auto Drive 关闭：走不动了");
            if (g_kind == Kind::Car && !roadNow() && ++g_stuckTimes >= 2) byRoad(ped, v, coords(v), "got stuck twice", false);
            const bool behind = !air() && vehicleNear(offset(v, 0.f, -6.5f, 0.f), v);
            log("standing still for %.0f s (%s ahead, %s behind), trying again (%d)", now - g_stillSince,
                ahead ? "a vehicle" : "nothing", behind ? "a vehicle" : "nothing", g_retries);
            if (air() || ahead || behind) {
                g_stillSince = now;
                giveTask(ped, v);
            } else {
                TASK::CLEAR_PED_TASKS(ped, FALSE, FALSE);
                g_phase = Phase::Reversing;
                g_phaseUntil = now + kReverseFor;
            }
        }
    } else {
        g_stillSince = -1;
        if (speed > 5.f) g_retries = 0;
    }
}

// 面板改值：dir 1 加/切换，-1 减（开关和风格只有一档，左右都切）
void panelAdjust(int row, int dir) {
    switch (row) {
        case 0: toggle(); break;
        case 1: cycleStyle(); break;
        default: cycleSpeed(); break;
    }
}

// 面板导航：方向键 / 十字键上下选、左右改，Enter / A 也能切换；按住 LB 时十字键是功能组合键，不拿来导航
void panelInput() {
    static bool up = false, down = false, left = false, right = false, enter = false;
    bool u = keyEdge(VK_UP, up), d = keyEdge(VK_DOWN, down);
    bool l = keyEdge(VK_LEFT, left), r = keyEdge(VK_RIGHT, right), e = keyEdge(VK_RETURN, enter);
    VhPad pad{};
    static WORD prev = 0;
    const WORD cur = getPadState(&pad) ? pad.buttons : 0;
    auto hit = [&](WORD bit) { return (cur & bit) && !(prev & bit); };
    if (!(cur & kPadLB)) {
        if (hit(kPadDpadUp)) u = true;
        if (hit(kPadDpadDown)) d = true;
        if (hit(kPadDpadLeft)) l = true;
        if (hit(kPadDpadRight)) r = true;
    }
    if (hit(0x1000)) e = true;  // 手柄 A
    prev = cur;
    if (!g_panelOpen) return;
    if (u) g_menuRow = (g_menuRow + 2) % 3;
    if (d) g_menuRow = (g_menuRow + 1) % 3;
    if (l || r) panelAdjust(g_menuRow, r ? 1 : -1);
    else if (e) panelAdjust(g_menuRow, 1);
}

// 左上角小面板：Auto Drive 开关 / 风格 / 速度
void drawPanel() {
    if (!g_panelOpen) return;
    const float x = 0.01f, y = 0.02f, w = 0.22f, h = 0.105f;
    drawRect(x, y, w, h, 0x000000B0u);
    const char* names[3] = {"Auto Drive", "Style", "Speed"};
    const float lh = 0.024f, fs = 0.016f;
    for (int i = 0; i < 3; ++i) {
        const float ly = y + 0.008f + i * lh;
        if (i == g_menuRow) drawRect(x + 0.004f, ly - 0.002f, w - 0.008f, lh - 0.002f, 0xFFFFFF2Au);
        drawText(names[i], x + 0.008f, ly, fs, 0xFFFFFFFFu, 0);
        char buf[32];
        const char* val = "";
        if (i == 0) val = g_phase != Phase::Off ? "ON" : "OFF";
        else if (i == 1) val = kStyles[g_style].name;
        else {
            snprintf(buf, sizeof buf, "%d km/h", kSpeedSteps[g_speedIdx]);
            val = buf;
        }
        drawText(val, x + w - 0.008f, ly, fs, 0xFFE0C890u, 2);
    }
    drawText("F2 / LB+Up: panel   F1: on/off", x + 0.008f, y + 0.008f + 3 * lh + 0.002f, 0.014f, 0xC8D0D8FFu, 0);
}

void tick() {
    driveTick();
    if (g_panelOpen) {
        // 面板开着时方向键 / 十字键 / A 归面板用，游戏那边屏蔽掉；面板关闭后自动归还
        blockGameInput(VH_BLOCK_PAD_NAV);
        blockGameKey(VK_UP);
        blockGameKey(VK_DOWN);
        blockGameKey(VK_LEFT);
        blockGameKey(VK_RIGHT);
        blockGameKey(VK_RETURN);
    }
    panelInput();
    drawPanel();
}

void scriptMain() {
    loadSettings();
    log("AutoDrive loaded: speed=%d km/h, style=%s", kSpeedSteps[g_speedIdx], kStyles[g_style].name);
    while (true) {
        tick();
        WAIT(0);
    }
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        scriptRegister(hModule, scriptMain);
    } else if (reason == DLL_PROCESS_DETACH) {
        scriptUnregister(hModule);
    }
    return TRUE;
}
