// Aimbot.asi - 独立锁点自瞄（拆自 NENYOO 的 Lock-on Aimbot 思路，用 ViceHook SDK 重写）
// 瞄准时把准星平滑吸到目标骨骼点（头 / 胸 / 腿），右摇杆左右拨动切换目标
// 按键：
//   键盘  F3 开/关面板，面板打开时方向键 + Enter 操作（Aimbot 开关在面板第一行）
//   手柄  RB + 十字键上 开/关面板，面板打开时十字键 + A 操作，右摇杆左右拨动换目标
// 面板关闭时不占用任何游戏按键
//
// 设置保存在 mods\Aimbot.ini，日志在 mods\Aimbot.log

#define NOMINMAX
#include <windows.h>
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <chrono>
#include <cstdarg>
#include "main.h"
#include "natives.h"
#include "types.h"

namespace {

// ---------- 配置 ----------
struct Config {
    bool on = true;             // 总开关（默认开，只在瞄准时生效；面板第一行可关）
    int part = 0;               // 0 头 1 胸 2 腿
    int fov = 12;               // 准星 FOV 圈半径，屏幕高度百分比
    int maxDist = 100;          // 最远目标距离（米）
    float smooth = 14.f;        // 每帧最多转多少度
    bool visibleOnly = true;    // 仅视觉内：只锁看得见的
    bool peopleOnly = true;     // 只锁人（不锁动物）
    bool policeOnly = false;    // 只锁警察
    bool skipVehicles = false;  // 跳过车里的人
    bool fightingOnly = false;  // 只锁正在打你的人
    bool onlyAiming = true;     // 只在按住瞄准时锁定
    bool snap = false;          // 瞬间吸附（关掉就是平滑）
    bool showFov = true;        // 画 FOV 圈
    bool showLock = true;       // 画锁定框
} g_cfg;

// 骨骼 ID（沿用 GTA V 的常用值，取不到就退回身高偏移）
constexpr int kBoneId[3] = {31086, 23553, 58271};
constexpr float kFallbackUp[3] = {0.62f, 0.22f, -0.35f};
const char* const kPartNames[3] = {"Head", "Chest", "Leg"};

// 面板菜单（行号对应下方 adjustMenu）
constexpr int kMenuRows = 11;
const char* const kMenuNames[kMenuRows] = {
    "Aimbot", "Part", "FOV", "Smooth", "Aim Snap", "Visible Only",
    "People Only", "Skip Vehicles", "Police Only", "Fighting You", "Only While Aiming"};

// 手柄按钮位（XInput）
constexpr WORD kPadLB = 0x0100;
constexpr WORD kPadRB = 0x0200;
constexpr WORD kPadDpadUp = 0x0001;
constexpr WORD kPadDpadDown = 0x0002;
constexpr WORD kPadDpadLeft = 0x0004;
constexpr WORD kPadDpadRight = 0x0008;
constexpr WORD kPadA = 0x1000;

// NENYOO 用的相机设置 native（ViceHook 0.10.0 的 natives.h 没收录，但游戏里有）
constexpr uint64_t kSetCamHeadingPitch = 0x9de5429c2d9ab686ull;
constexpr uint64_t kGetPedNearbyPeds = 0x8173B594DC070A03ull;
constexpr uint64_t kShapeStart = 0x5CE1AA79C886F927ull;
constexpr uint64_t kShapeResult = 0xAEF704E212175383ull;

constexpr double kScanEvery = 0.25;
constexpr double kSelectEvery = 0.10;
constexpr double kStickCool = 0.30;
constexpr float kRad2Deg = 57.29577951f;
constexpr float kDeg2Rad = 0.01745329252f;

// ---------- 全局状态 ----------
struct Cand {
    Entity ped;
    Vector3 aim;
    float sx = 0, sy = 0, dist = 0, radius = 0;
};
std::vector<Cand> g_cands;      // 附近活人
std::vector<Cand> g_inFov;      // 当前 FOV 圈内、可见的目标（按准星距离排序）
Entity g_target{};              // 当前锁定的目标
Vector3 g_targetAim{};
float g_targetDist = 0;
double g_nextScan = 0, g_nextSelect = 0, g_stickCool = 0, g_nextLearn = 0;
int g_stickDir = 0;             // 右摇杆上次方向：1 右，-1 左
Entity g_forcePed{};            // 右摇杆刚切到的目标
double g_forceUntil = 0;
bool g_camNativeOk = false;
bool g_logged = false;
std::vector<uint32_t> g_policeModels;  // 通缉时学到的警察模型 hash
int g_menuRow = 0;              // 面板当前选中的行
bool g_panelOpen = false;       // 面板是否显示（F3 开关）
WORD g_lastPadButtons = 0;      // 手柄上一帧按钮，做边缘检测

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
    std::ofstream f(moduleDir() + L"Aimbot.log", std::ios::app);
    if (f) {
        SYSTEMTIME t{};
        GetLocalTime(&t);
        char line[640];
        snprintf(line, sizeof line, "[%02d:%02d:%02d] %s\n", t.wHour, t.wMinute, t.wSecond, buf);
        f << line;
    }
}

void notify(const char* utf8) { showNotification(utf8); }

bool nativeOk(uint64_t nid) {
    static std::vector<std::pair<uint64_t, bool>> cache;
    for (const auto& c : cache)
        if (c.first == nid) return c.second;
    bool ok = nativeExists(nid) != FALSE;
    cache.emplace_back(nid, ok);
    return ok;
}

Vector3 vec(float x, float y, float z) { return Vector3{x, y, z, 0.f}; }
float dist(Vector3 a, Vector3 b) {
    float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}
float normAngle(float a) {
    while (a > 180.f) a -= 360.f;
    while (a < -180.f) a += 360.f;
    return a;
}

// 窗口宽高比（ViceHook 的 overlay 坐标是窗口 0..1，画圆要按宽高比换算）
float winAspect() {
    static float aspect = 0.f;
    RECT r{};
    HWND h = GetForegroundWindow();
    if (h && GetClientRect(h, &r) && r.right > r.left && r.bottom > r.top)
        aspect = float(r.right - r.left) / float(r.bottom - r.top);
    else if (aspect <= 0.f)
        aspect = float(GetSystemMetrics(SM_CXSCREEN)) / float(std::max(1, GetSystemMetrics(SM_CYSCREEN)));
    return aspect > 0.1f ? aspect : 1.777f;
}

// ---------- 配置读写 ----------
void loadSettings() {
    static bool loaded = false;
    if (loaded) return;
    loaded = true;
    std::ifstream f(moduleDir() + L"Aimbot.ini");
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
        if (k == "on") g_cfg.on = atoi(v.c_str()) != 0;
        else if (k == "part") g_cfg.part = std::max(0, std::min(2, atoi(v.c_str())));
        else if (k == "fov") g_cfg.fov = std::max(3, std::min(35, atoi(v.c_str())));
        else if (k == "max_dist") g_cfg.maxDist = std::max(20, std::min(300, atoi(v.c_str())));
        else if (k == "smooth") g_cfg.smooth = std::max(1.f, std::min(90.f, float(atof(v.c_str()))));
        else if (k == "visible_only") g_cfg.visibleOnly = atoi(v.c_str()) != 0;
        else if (k == "people_only") g_cfg.peopleOnly = atoi(v.c_str()) != 0;
        else if (k == "police_only") g_cfg.policeOnly = atoi(v.c_str()) != 0;
        else if (k == "skip_vehicles") g_cfg.skipVehicles = atoi(v.c_str()) != 0;
        else if (k == "fighting_only") g_cfg.fightingOnly = atoi(v.c_str()) != 0;
        else if (k == "only_aiming") g_cfg.onlyAiming = atoi(v.c_str()) != 0;
        else if (k == "snap") g_cfg.snap = atoi(v.c_str()) != 0;
        else if (k == "show_fov") g_cfg.showFov = atoi(v.c_str()) != 0;
        else if (k == "show_lock") g_cfg.showLock = atoi(v.c_str()) != 0;
        else if (k == "police_models") {
            g_policeModels.clear();
            size_t pos = 0;
            while (pos < v.size() && g_policeModels.size() < 32) {
                auto comma = v.find(',', pos);
                std::string item = v.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                const unsigned long m = strtoul(item.c_str(), nullptr, 10);
                if (m) g_policeModels.push_back(uint32_t(m));
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
        }
    }
}

void saveSettings() {
    std::ofstream f(moduleDir() + L"Aimbot.ini", std::ios::trunc);
    if (!f) return;
    f << "on=" << (g_cfg.on ? 1 : 0) << "\n";
    f << "part=" << g_cfg.part << "\n";
    f << "fov=" << g_cfg.fov << "\n";
    f << "max_dist=" << g_cfg.maxDist << "\n";
    f << "smooth=" << g_cfg.smooth << "\n";
    f << "visible_only=" << (g_cfg.visibleOnly ? 1 : 0) << "\n";
    f << "people_only=" << (g_cfg.peopleOnly ? 1 : 0) << "\n";
    f << "police_only=" << (g_cfg.policeOnly ? 1 : 0) << "\n";
    f << "skip_vehicles=" << (g_cfg.skipVehicles ? 1 : 0) << "\n";
    f << "fighting_only=" << (g_cfg.fightingOnly ? 1 : 0) << "\n";
    f << "only_aiming=" << (g_cfg.onlyAiming ? 1 : 0) << "\n";
    f << "snap=" << (g_cfg.snap ? 1 : 0) << "\n";
    f << "show_fov=" << (g_cfg.showFov ? 1 : 0) << "\n";
    f << "show_lock=" << (g_cfg.showLock ? 1 : 0) << "\n";
    f << "police_models=";
    for (size_t i = 0; i < g_policeModels.size(); ++i)
        f << (i ? "," : "") << g_policeModels[i];
    f << "\n";
}

// ---------- 目标过滤 ----------
// 判断警察：优先用通缉时学到的警察模型；还没学到就退而求其次，通缉中且正在打你的算警察
bool isPolice(const Entity& ped, const Entity& me) {
    if (!g_policeModels.empty()) {
        const uint32_t model = uint32_t(ENTITY::GET_ENTITY_MODEL(ped));
        for (uint32_t m : g_policeModels)
            if (m == model) return true;
        return false;
    }
    return PLAYER::GET_PLAYER_WANTED_LEVEL(me) > 0 && PED::IS_PED_IN_COMBAT(ped, me);
}

// 被通缉时，把正在打你的附近人的模型记成警察模型（最多 32 个）
void learnPolice(const Entity& me) {
    if (!g_cfg.policeOnly || g_policeModels.size() >= 32) return;
    if (PLAYER::GET_PLAYER_WANTED_LEVEL(me) <= 0) return;
    bool changed = false;
    for (const Cand& c : g_cands) {
        if (!PED::IS_PED_IN_COMBAT(c.ped, me)) continue;
        const uint32_t model = uint32_t(ENTITY::GET_ENTITY_MODEL(c.ped));
        if (!model) continue;
        bool have = false;
        for (uint32_t m : g_policeModels)
            if (m == model) have = true;
        if (!have) {
            g_policeModels.push_back(model);
            changed = true;
        }
    }
    if (changed) {
        saveSettings();
        log("police models learned, total %d", int(g_policeModels.size()));
    }
}

// ---------- 附近目标扫描 ----------
bool readablePtr(uint64_t p, size_t n) {
    if (p < 0x10000 || p + n < p) return false;
    MEMORY_BASIC_INFORMATION mi;
    for (uint64_t q = p & ~0xFFFull; q < p + n; q += 0x1000)
        if (!VirtualQuery(reinterpret_cast<void*>(q), &mi, sizeof(mi)) || mi.State != MEM_COMMIT ||
            (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mi.Protect & 0xEE))
            return false;
    return true;
}

// GTA VI 的 GET_PED_NEARBY_PEDS 把托管数组指针写进缓冲区第一格，数组从第 5 个 qword 开始是 16 字节实体引用
template <typename Fill, typename Accept>
bool scanManaged(Fill fill, Accept accept) {
    alignas(16) uint64_t buf[8] = {};
    fill(reinterpret_cast<Any>(buf));
    uint64_t arr = buf[0];
    if (!readablePtr(arr, 0x30)) return false;
    const uint64_t* q = reinterpret_cast<const uint64_t*>(arr);
    uint64_t count = q[2];
    if (count > 512) return false;
    if (count == 0) return true;
    if (!readablePtr(arr + 0x28, size_t(count) * 16)) return false;
    for (uint64_t i = 0; i < count; ++i) {
        Entity e;
        e.a = q[5 + i * 2];
        e.b = q[6 + i * 2];
        if (e.valid()) accept(e);
    }
    return true;
}

void scanNearby(const Entity& me, const Vector3& origin) {
    g_cands.clear();
    const float reach = float(g_cfg.maxDist) + 15.f;
    auto add = [&](const Entity& p) {
        if (!p.valid() || p == me || g_cands.size() >= 64) return;
        for (const Cand& c : g_cands)
            if (c.ped == p) return;
        if (!ENTITY::DOES_ENTITY_EXIST(p) || !ENTITY::IS_ENTITY_A_PED(p) || PED::IS_PED_A_PLAYER(p)) return;
        if (ENTITY::IS_ENTITY_DEAD(p) || ENTITY::GET_ENTITY_HEALTH(p) <= 0) return;
        if (g_cfg.peopleOnly && !PED::IS_PED_HUMAN(p)) return;
        if (g_cfg.skipVehicles && PED::IS_PED_IN_ANY_VEHICLE(p, FALSE, FALSE, FALSE)) return;
        if (g_cfg.fightingOnly && !PED::IS_PED_IN_COMBAT(p, me)) return;
        if (g_cfg.policeOnly && !isPolice(p, me)) return;
        if (dist(ENTITY::GET_ENTITY_COORDS(p, FALSE), origin) > reach) return;
        g_cands.push_back({p, {}, 0, 0, 0, 0});
    };
    const bool managed = nativeOk(kGetPedNearbyPeds) &&
                         scanManaged([&](Any buf) { PED::GET_PED_NEARBY_PEDS(me, buf, -1); }, add);
    if (!managed) {
        // 兜底：围绕玩家环采样最近的人
        const float r = g_cfg.maxDist * 0.6f;
        for (int i = -1; i < 8 && g_cands.size() < 32; ++i) {
            Vector3 p = origin;
            if (i >= 0) {
                p.x += r * std::cos(i * 0.785398f);
                p.y += r * std::sin(i * 0.785398f);
            }
            Entity found{};
            if (PED::GET_CLOSEST_PED(p, float(g_cfg.maxDist) * 0.5f, TRUE, TRUE, reinterpret_cast<Any>(&found), FALSE, FALSE, FALSE, FALSE))
                add(found);
        }
    }
}

// 目标骨骼点：优先用骨骼坐标，失败就按身高偏移估算
Vector3 bonePos(const Entity& ped, int part) {
    const Vector3 base = ENTITY::GET_ENTITY_COORDS(ped, FALSE);
    const Vector3 b = PED::GET_PED_BONE_COORDS(ped, kBoneId[part], vec(0, 0, 0));
    const float d = dist(b, base);
    if (std::isfinite(b.x) && std::isfinite(b.y) && std::isfinite(b.z) && d > 0.05f && d < 2.5f) return b;
    return vec(base.x, base.y, base.z + kFallbackUp[part]);
}

// 世界坐标 -> 屏幕 0..1（先试原生投影，失败再用相机矩阵算）
bool project(const Vector3& w, float* sx, float* sy) {
    static bool nativeWorked = false;
    static int nativeFails = 0;
    if (nativeOk(0x3374F13934AF2850ull) && nativeFails < 600) {
        alignas(16) float x[4] = {}, y[4] = {};
        const BOOL on = GRAPHICS::GET_SCREEN_COORD_FROM_WORLD_COORD(w, reinterpret_cast<Any>(x), reinterpret_cast<Any>(y));
        if (on && x[0] >= 0.f && x[0] <= 1.f && y[0] >= 0.f && y[0] <= 1.f) {
            nativeWorked = true;
            *sx = x[0];
            *sy = y[0];
            return true;
        }
        if (nativeWorked) return false;
        ++nativeFails;
    }
    const Vector3 cam = CAM::GET_FINAL_RENDERED_CAM_COORD();
    Vector3 rot = CAM::GET_FINAL_RENDERED_CAM_ROT(2);
    float fov = CAM::GET_FINAL_RENDERED_CAM_FOV();
    if (!(fov > 1.f && fov < 170.f)) fov = 50.f;
    // 相机旋转单位未知：绝对值明显超过弧度范围就按度算
    const bool deg = std::fabs(rot.x) > 3.3f || std::fabs(rot.z) > 3.3f;
    const float k = deg ? kDeg2Rad : 1.f;
    const float yaw = rot.z * k, pitch = rot.x * k;
    const Vector3 fwd = vec(-std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), std::sin(pitch));
    const Vector3 right = vec(std::cos(yaw), std::sin(yaw), 0.f);
    const Vector3 up = vec(right.y * fwd.z - right.z * fwd.y, right.z * fwd.x - right.x * fwd.z, right.x * fwd.y - right.y * fwd.x);
    const Vector3 d = vec(w.x - cam.x, w.y - cam.y, w.z - cam.z);
    const float zf = d.x * fwd.x + d.y * fwd.y + d.z * fwd.z;
    if (zf < 0.2f) return false;
    const float th = std::tan(fov * 0.5f * kDeg2Rad);
    const float aspect = winAspect();
    const float nx = (d.x * right.x + d.y * right.y + d.z * right.z) / (zf * th * aspect);
    const float ny = (d.x * up.x + d.y * up.y + d.z * up.z) / (zf * th);
    *sx = 0.5f + nx * 0.5f;
    *sy = 0.5f - ny * 0.5f;
    return *sx >= 0.f && *sx <= 1.f && *sy >= 0.f && *sy <= 1.f;
}

// 视线检测：相机到目标骨骼之间有没有墙
bool visible(const Vector3& cam, const Cand& t, const Entity& ignore, const Entity& myVeh) {
    if (!g_cfg.visibleOnly) return true;
    if (!nativeOk(kShapeStart) || !nativeOk(kShapeResult)) return true;
    const int h = SHAPETEST::START_EXPENSIVE_SYNCHRONOUS_SHAPE_TEST_LOS_PROBE(cam, t.aim, -1, ignore, 7);
    if (h <= 0) return true;
    alignas(16) uint64_t hit[2] = {}, end[2] = {}, normal[2] = {}, ent[2] = {};
    const uint32_t st = uint32_t(SHAPETEST::GET_SHAPE_TEST_RESULT(h, reinterpret_cast<Any>(hit), reinterpret_cast<Any>(end),
                                                                 reinterpret_cast<Any>(normal), reinterpret_cast<Any>(ent), FALSE));
    if (st != 2) return true;
    if (!(hit[0] & 0xFF)) return true;
    Vector3 at;
    std::memcpy(&at, end, sizeof(at));
    Entity e;
    e.a = ent[0];
    e.b = ent[1];
    return e == t.ped || dist(at, t.aim) <= 0.65f || (e.valid() && e == myVeh);
}

// 选出准星 FOV 圈内、可见、离准星最近的目标
void selectTarget(const Entity& me, const Vector3& cam) {
    g_inFov.clear();
    const Vector3 origin = ENTITY::GET_ENTITY_COORDS(me, FALSE);
    const float aspect = winAspect();
    const float maxR = float(g_cfg.fov) * 0.01f;
    const Entity myVeh = PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE) ? PED::GET_VEHICLE_PED_IS_USING(me, FALSE) : Entity{};
    for (const Cand& c : g_cands) {
        if (!ENTITY::DOES_ENTITY_EXIST(c.ped) || ENTITY::IS_ENTITY_DEAD(c.ped) || ENTITY::GET_ENTITY_HEALTH(c.ped) <= 0) continue;
        Cand t = c;
        t.aim = bonePos(c.ped, g_cfg.part);
        t.dist = dist(t.aim, origin);
        if (t.dist > float(g_cfg.maxDist)) continue;
        if (myVeh.valid() && PED::IS_PED_IN_ANY_VEHICLE(t.ped, FALSE, FALSE, FALSE) && PED::GET_VEHICLE_PED_IS_USING(t.ped, FALSE) == myVeh) continue;
        if (!project(t.aim, &t.sx, &t.sy)) continue;
        const float dx = (t.sx - 0.5f) * aspect, dy = t.sy - 0.5f;
        t.radius = std::sqrt(dx * dx + dy * dy);
        if (t.radius > maxR) continue;
        g_inFov.push_back(t);
    }
    std::sort(g_inFov.begin(), g_inFov.end(), [](const Cand& a, const Cand& b) { return a.radius < b.radius; });
    // 最多对最近的 3 个做视线检测，避免每帧太多射线
    std::vector<Cand> ok;
    int probes = 0;
    for (const Cand& t : g_inFov) {
        if (probes >= 3) break;
        if (g_cfg.visibleOnly) ++probes;
        if (visible(cam, t, myVeh.valid() ? myVeh : me, myVeh)) ok.push_back(t);
    }
    g_inFov.swap(ok);
    // 保持当前目标，避免在几个人之间来回跳
    Entity pick{};
    for (const Cand& t : g_inFov)
        if (t.ped == g_target) pick = t.ped;
    if (!pick.valid()) {
        // 右摇杆刚切过的目标优先
        if (g_forcePed.valid() && nowSec() < g_forceUntil) {
            for (const Cand& t : g_inFov)
                if (t.ped == g_forcePed) pick = t.ped;
        }
        if (!pick.valid() && !g_inFov.empty()) pick = g_inFov[0].ped;
    }
    g_target = pick;
    if (!pick.valid()) {
        g_targetDist = 0;
        return;
    }
    for (const Cand& t : g_inFov)
        if (t.ped == pick) {
            g_targetAim = t.aim;
            g_targetDist = t.dist;
            break;
        }
}

// 右摇杆左右拨动：在 FOV 内的目标里换下一个
void stickSwitch() {
    if (g_inFov.size() < 2) return;
    VhPad pad{};
    if (!getPadState(&pad)) return;
    const int dir = pad.thumbRX > 18000 ? 1 : (pad.thumbRX < -18000 ? -1 : 0);
    const double now = nowSec();
    if (dir == 0) {
        g_stickDir = 0;
        return;
    }
    if (dir == g_stickDir || now < g_stickCool) return;
    g_stickDir = dir;
    g_stickCool = now + kStickCool;
    int cur = 0;
    for (size_t i = 0; i < g_inFov.size(); ++i)
        if (g_inFov[i].ped == g_target) cur = int(i);
    const int next = (cur + dir + int(g_inFov.size())) % int(g_inFov.size());
    g_forcePed = g_inFov[next].ped;
    g_forceUntil = now + 2.0;
    g_target = g_forcePed;
    g_targetAim = g_inFov[next].aim;
    g_targetDist = g_inFov[next].dist;
    log("stick switch -> target %d/%d (%.0f m)", next + 1, int(g_inFov.size()), g_targetDist);
}

// 把相机转向目标骨骼点，用 NENYOO 同款相机 native
void turnCamera(const Entity& me) {
    if (!g_target.valid() || !g_targetAim.x) return;
    if (!g_camNativeOk) return;
    const Vector3 cam = CAM::GET_GAMEPLAY_CAM_COORD();
    const Vector3 d = vec(g_targetAim.x - cam.x, g_targetAim.y - cam.y, g_targetAim.z - cam.z);
    const float flat = std::sqrt(d.x * d.x + d.y * d.y);
    if (flat < 0.01f) return;
    const float yawTarget = std::atan2(-d.x, d.y) * kRad2Deg;    // 世界朝向（0 北，顺时针）
    const float pitchTarget = std::atan2(d.z, flat) * kRad2Deg;  // 向上为正
    // 当前相机角度
    Vector3 rot = CAM::GET_GAMEPLAY_CAM_ROT(2);
    const bool deg = std::fabs(rot.x) > 3.3f || std::fabs(rot.z) > 3.3f;
    const float curYaw = deg ? rot.z : rot.z * kRad2Deg;
    const float curPitch = deg ? rot.x : rot.x * kRad2Deg;
    const float step = g_cfg.snap ? 180.f : g_cfg.smooth;  // 每帧最多转多少度
    const float dyaw = std::max(-step, std::min(step, normAngle(yawTarget - curYaw)));
    const float dpitch = std::max(-step, std::min(step, pitchTarget - curPitch));
    const float newYaw = curYaw + dyaw;
    const float newPitch = curPitch + dpitch;
    const float playerHeading = ENTITY::GET_ENTITY_HEADING(me);
    const float relHeading = normAngle(newYaw - playerHeading);
    vh::invoke<void>(kSetCamHeadingPitch, relHeading, newPitch, 0.0f);
    if (!g_logged) {
        g_logged = true;
        log("camera native call: relHeading=%.1f pitch=%.1f (cur yaw=%.1f pitch=%.1f, target yaw=%.1f pitch=%.1f, deg=%d)",
            relHeading, newPitch, curYaw, curPitch, yawTarget, pitchTarget, deg ? 1 : 0);
    }
}

// ---------- 绘制 ----------
void dot(float x, float y, float w, float h, uint32_t rgba) { drawRect(x - w * 0.5f, y - h * 0.5f, w, h, rgba); }

void drawRing(float aspect) {
    constexpr float kTau = 6.2831853f;
    const float radius = float(g_cfg.fov) * 0.01f;
    const float size = 0.0022f;
    const int segments = std::clamp(int(kTau * radius / (3.f * size)), 32, 96);
    const uint32_t colour = g_target.valid() ? 0x91DDC695u : 0xE1E8EF68u;
    const float step = kTau / float(segments), c = std::cos(step), s = std::sin(step);
    float x = radius, y = 0;
    for (int i = 0; i < segments; ++i) {
        dot(0.5f + x / aspect, 0.5f + y, size / aspect, size, colour);
        const float nx = x * c - y * s;
        y = x * s + y * c;
        x = nx;
    }
}

void drawLock(float aspect) {
    if (!g_target.valid()) return;
    float sx, sy;
    if (!project(g_targetAim, &sx, &sy)) return;
    const float half = 0.006f, side = half * 2.f, stroke = 0.0016f;
    const uint32_t colour = 0x91DDC6E8u;
    const float left = sx - half / aspect, top = sy - half;
    drawRect(left, top, side / aspect, stroke, colour);
    drawRect(left, top + side - stroke, side / aspect, stroke, colour);
    drawRect(left, top + stroke, stroke / aspect, side - 2.f * stroke, colour);
    drawRect(left + (side - stroke) / aspect, top + stroke, stroke / aspect, side - 2.f * stroke, colour);
}

// 当前行的值文本
void menuValue(int row, char* buf, size_t cap) {
    switch (row) {
        case 0: snprintf(buf, cap, "%s", g_cfg.on ? "ON" : "OFF"); break;
        case 1: snprintf(buf, cap, "%s", kPartNames[g_cfg.part]); break;
        case 2: snprintf(buf, cap, "%d%%", g_cfg.fov); break;
        case 3: snprintf(buf, cap, "%.0f", g_cfg.smooth); break;
        case 4: snprintf(buf, cap, "%s", g_cfg.snap ? "ON" : "OFF"); break;
        case 5: snprintf(buf, cap, "%s", g_cfg.visibleOnly ? "ON" : "OFF"); break;
        case 6: snprintf(buf, cap, "%s", g_cfg.peopleOnly ? "ON" : "OFF"); break;
        case 7: snprintf(buf, cap, "%s", g_cfg.skipVehicles ? "ON" : "OFF"); break;
        case 8: snprintf(buf, cap, "%s", g_cfg.policeOnly ? "ON" : "OFF"); break;
        case 9: snprintf(buf, cap, "%s", g_cfg.fightingOnly ? "ON" : "OFF"); break;
        default: snprintf(buf, cap, "%s", g_cfg.onlyAiming ? "ON" : "OFF"); break;
    }
}

void drawPanel() {
    if (!g_panelOpen) return;
    const float x = 0.01f, y = 0.02f, w = 0.245f, h = 0.275f;
    drawRect(x, y, w, h, 0x000000B0u);
    const float lh = 0.021f, fs = 0.0155f;
    for (int i = 0; i < kMenuRows; ++i) {
        const float ly = y + 0.008f + i * lh;
        if (i == g_menuRow) drawRect(x + 0.004f, ly - 0.002f, w - 0.008f, lh - 0.001f, 0xFFFFFF2Au);
        drawText(kMenuNames[i], x + 0.008f, ly, fs, 0xFFFFFFFFu, 0);
        char val[32];
        menuValue(i, val, sizeof val);
        drawText(val, x + w - 0.008f, ly, fs, 0xFFE0C890u, 2);
    }
    const float ty = y + 0.008f + kMenuRows * lh + 0.003f;
    char buf[96];
    if (g_target.valid())
        snprintf(buf, sizeof buf, "Target %.0f m (%d)   D-pad: select", g_targetDist, int(g_inFov.size()));
    else
        snprintf(buf, sizeof buf, "F3 / RB+Up: panel   D-pad: select");
    drawText(buf, x + 0.008f, ty, 0.014f, 0xC8D0D8FFu, 0);
}

// ---------- 主循环 ----------
bool keyPressed(int vk) {
    static bool down[256]{};
    const bool now = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool hit = now && !down[vk & 0xFF];
    down[vk & 0xFF] = now;
    return hit;
}

// 面板改值：dir 1 加/开，-1 减/关
void adjustMenu(int row, int dir) {
    switch (row) {
        case 0:
            g_cfg.on = !g_cfg.on;
            g_target = Entity{};
            g_inFov.clear();
            g_forcePed = Entity{};
            g_logged = false;
            break;
        case 1:
            g_cfg.part = (g_cfg.part + 3 + (dir > 0 ? 1 : -1)) % 3;
            g_target = Entity{};
            break;
        case 2: g_cfg.fov = std::clamp(g_cfg.fov + dir, 3, 35); break;
        case 3: g_cfg.smooth = std::clamp(g_cfg.smooth + dir * 2.f, 1.f, 90.f); break;
        case 4: g_cfg.snap = !g_cfg.snap; break;
        case 5: g_cfg.visibleOnly = !g_cfg.visibleOnly; break;
        case 6: g_cfg.peopleOnly = !g_cfg.peopleOnly; break;
        case 7: g_cfg.skipVehicles = !g_cfg.skipVehicles; break;
        case 8: g_cfg.policeOnly = !g_cfg.policeOnly; break;
        case 9: g_cfg.fightingOnly = !g_cfg.fightingOnly; break;
        default: g_cfg.onlyAiming = !g_cfg.onlyAiming; break;
    }
    saveSettings();
    log("menu %s -> %d (dir %d)", kMenuNames[row], row, dir);
}

// 面板开关与导航：键盘 F3 / 手柄 RB+十字键上 开关面板；面板打开时方向键 / 十字键上下选、左右改，Enter / A 也能切换
void panelInput() {
    // 键盘 F3 开关面板
    if (keyPressed(VK_F3)) {
        g_panelOpen = !g_panelOpen;
        notify(g_panelOpen ? "Aimbot 面板打开" : "Aimbot 面板关闭");
        log("panel: %s", g_panelOpen ? "open" : "closed");
    }
    VhPad pad{};
    const bool padOk = getPadState(&pad) != FALSE;
    const WORD btn = padOk ? pad.buttons : 0;
    const WORD prev = g_lastPadButtons;
    g_lastPadButtons = btn;
    auto hit = [&](WORD bit) { return (btn & bit) && !(prev & bit); };
    // 手柄 RB+十字键上：开关面板（组合键，不占游戏单个按键）
    const WORD combo = kPadRB | kPadDpadUp;
    if ((btn & combo) == combo && (prev & combo) != combo) {
        g_panelOpen = !g_panelOpen;
        notify(g_panelOpen ? "Aimbot 面板打开" : "Aimbot 面板关闭");
        log("panel: %s", g_panelOpen ? "open" : "closed");
        return;
    }
    if (!g_panelOpen) return;
    // 面板打开时的导航（面板关着不读这些键）
    bool up = keyPressed(VK_UP), down = keyPressed(VK_DOWN);
    bool left = keyPressed(VK_LEFT), right = keyPressed(VK_RIGHT), enter = keyPressed(VK_RETURN);
    if (hit(kPadDpadUp) && !(btn & kPadRB)) up = true;
    if (hit(kPadDpadDown)) down = true;
    if (hit(kPadDpadLeft)) left = true;
    if (hit(kPadDpadRight)) right = true;
    if (hit(kPadA)) enter = true;
    if (up) g_menuRow = (g_menuRow + kMenuRows - 1) % kMenuRows;
    if (down) g_menuRow = (g_menuRow + 1) % kMenuRows;
    if (left || right) adjustMenu(g_menuRow, right ? 1 : -1);
    else if (enter) adjustMenu(g_menuRow, 1);
}

void tick() {
    loadSettings();
    panelInput();
    if (g_panelOpen) {
        // 面板开着时方向键 / 十字键 / A 归面板用，游戏那边屏蔽掉；面板关闭后自动归还
        blockGameInput(VH_BLOCK_PAD_NAV);
        blockGameKey(VK_UP);
        blockGameKey(VK_DOWN);
        blockGameKey(VK_LEFT);
        blockGameKey(VK_RIGHT);
        blockGameKey(VK_RETURN);
    }

    const double now = nowSec();
    const Entity me = PLAYER::PLAYER_PED_ID();
    const bool alive = me.valid() && ENTITY::DOES_ENTITY_EXIST(me) && !ENTITY::IS_ENTITY_DEAD(me);
    VhPad pad{};
    const bool padOk = getPadState(&pad) != FALSE;
    const bool holdAim = PLAYER::IS_PLAYER_FREE_AIMING(PLAYER::GET_PLAYER_INDEX()) != FALSE ||
                         (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 || (padOk && pad.leftTrigger > 60);
    const bool aiming = alive && (g_cfg.onlyAiming ? holdAim : true);

    if (g_cfg.on && alive) {
        if (!g_camNativeOk) {
            g_camNativeOk = nativeOk(kSetCamHeadingPitch) != FALSE;
            log("camera native 0x%016llX %s", kSetCamHeadingPitch, g_camNativeOk ? "available" : "MISSING");
        }
        const Vector3 origin = ENTITY::GET_ENTITY_COORDS(me, FALSE);
        if (now >= g_nextScan) {
            scanNearby(me, origin);
            g_nextScan = now + kScanEvery;
        }
        if (now >= g_nextLearn) {
            learnPolice(me);
            g_nextLearn = now + 1.0;
        }
        if (aiming) {
            if (now >= g_nextSelect || !g_target.valid()) {
                selectTarget(me, CAM::GET_GAMEPLAY_CAM_COORD());
                g_nextSelect = now + kSelectEvery;
            }
            stickSwitch();
            turnCamera(me);
        } else {
            g_target = Entity{};
            g_inFov.clear();
            g_stickDir = 0;
        }
    } else {
        g_target = Entity{};
        g_inFov.clear();
        g_cands.clear();
    }

    // overlay：FOV 圈 + 锁定框 + 左上角小面板
    const float aspect = winAspect();
    if (g_cfg.on && g_cfg.showFov && aiming) drawRing(aspect);
    if (g_cfg.on && g_cfg.showLock && aiming) drawLock(aspect);
    drawPanel();
}

void scriptMain() {
    loadSettings();
    log("Aimbot loaded (part=%s, fov=%d%%, max_dist=%d, smooth=%.0f, visible=%d, people=%d, police=%d, skipVeh=%d, fight=%d, onlyAim=%d, snap=%d)",
        kPartNames[g_cfg.part], g_cfg.fov, g_cfg.maxDist, g_cfg.smooth, g_cfg.visibleOnly ? 1 : 0, g_cfg.peopleOnly ? 1 : 0,
        g_cfg.policeOnly ? 1 : 0, g_cfg.skipVehicles ? 1 : 0, g_cfg.fightingOnly ? 1 : 0, g_cfg.onlyAiming ? 1 : 0,
        g_cfg.snap ? 1 : 0);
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
