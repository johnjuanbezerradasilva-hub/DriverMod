#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <stdint.h>

MYMODCFG(local.rivaldriveby, RivalDriveBy, 1.0, user)

#define SCAN_MS    500
#define DBY_CD_MS  3500
#define MAX_DIST   60.0f
#define MAX_TRACK  16

struct CVector { float x, y, z; };
typedef uint8_t (*Bool1_t)(void*);
typedef int     (*GetRef_t)(void*);
typedef uint8_t (*Los_t)(const CVector*, const CVector*, bool, bool, bool, bool, bool, bool, bool);
typedef void*   (*TaskNew_t)(unsigned);
typedef void*   (*DriveBy_t)(void*, void*, const float*, float, int8_t, int8_t, bool);
typedef void    (*SetTask_t)(void*, void*, int, bool);

static Bool1_t IsAlive, InGroup;
static GetRef_t GetPedRef;
static Los_t LineOfSightClear;
static TaskNew_t TaskNew;
static DriveBy_t DriveByC;
static SetTask_t SetTask;
static uint32_t *g_timeMs = nullptr, g_vtAuto = 0;
static uint8_t** g_vehPool = nullptr;

static void* g_lastPlayer = nullptr;
static uint32_t g_lastScan = 0, g_prevT = 0;

struct Cd { int ref; uint32_t ms; };
static Cd g_cd[MAX_TRACK];

static void GetPos(void* e, CVector* o) {
    uint8_t* m = *(uint8_t**)((uint8_t*)e + 0x14);
    const float* p = m ? (const float*)(m + 0x30) : (const float*)((uint8_t*)e + 4);
    o->x = p[0]; o->y = p[1]; o->z = p[2];
}
static inline int PedType(void* p) { return *(int*)((uint8_t*)p + 0x59C); }
static inline void* Pas(uint8_t* v, int i) { return *(void**)(v + 0x468 + 4*i); }

static bool IsRivalGang(int pt) {
    // Ballas(7), Vagos(9), Rifa(10), DaNang(11), Mafia(12), Aztecas(14)
    return pt == 7 || (pt >= 9 && pt <= 12) || pt == 14;
}

static bool HasFirearm(void* p) {
    uint8_t* weps = (uint8_t*)p + 0x5A4;
    for(int s = 2; s <= 5; ++s) {
        uint32_t wType = *(uint32_t*)(weps + s * 0x1C);
        uint32_t ammo  = *(uint32_t*)(weps + s * 0x1C + 0x0C);
        if(wType >= 22 && wType <= 33 && ammo > 0) return true;
    }
    return false;
}

static Cd* GetCd(int ref) {
    Cd* old = &g_cd[0];
    for(int i = 0; i < MAX_TRACK; ++i) {
        if(g_cd[i].ref == ref) return &g_cd[i];
        if(!g_cd[i].ref) { g_cd[i] = {ref, 0}; return &g_cd[i]; }
        if(g_cd[i].ms < old->ms) old = &g_cd[i];
    }
    *old = {ref, 0}; return old;
}

DECL_HOOKv(PlayerPed_ProcessControl, void* self)
{
    PlayerPed_ProcessControl(self);
    uint32_t now = *g_timeMs;
    if(self != g_lastPlayer || now < g_prevT) {
        g_lastPlayer = self; g_prevT = now; g_lastScan = now;
        for(int i = 0; i < MAX_TRACK; ++i) g_cd[i].ref = 0;
        return;
    }
    g_prevT = now;
    if(now - g_lastScan < SCAN_MS || !g_vehPool || !*g_vehPool) return;
    g_lastScan = now;

    uint8_t *vp = *g_vehPool, *obj = *(uint8_t**)vp, *flg = *(uint8_t**)(vp + 4); int sz = *(int*)(vp + 8);
    if(!obj || !flg || sz <= 0) return; if(sz > 110) sz = 110;

    CVector pPos; GetPos(self, &pPos);

    for(int i = 0; i < sz; ++i) {
        if(flg[i] & 0x80) continue;
        uint8_t* v = obj + (size_t)i * 0xA2C;
        if(*(uint32_t*)v != g_vtAuto) continue;

        CVector vPos; GetPos(v, &vPos);
        float dx = vPos.x-pPos.x, dy = vPos.y-pPos.y, dz = vPos.z-pPos.z;
        if(dx*dx + dy*dy + dz*dz > MAX_DIST * MAX_DIST) continue;

        bool checkedSight = false, canSee = false;
        for(int s = 0; s < 3; ++s) {
            void* p = Pas(v, s);
            if(!p || p == self || !IsAlive(p) || InGroup(p)) continue;
            if(!IsRivalGang(PedType(p)) || !HasFirearm(p)) continue;

            if(!checkedSight) {
                checkedSight = true;
                CVector a = {vPos.x, vPos.y, vPos.z + 0.7f}, b = {pPos.x, pPos.y, pPos.z + 0.6f};
                canSee = LineOfSightClear(&a, &b, true, false, false, true, true, false, false) != 0;
            }
            if(!canSee) break;

            Cd* cd = GetCd(GetPedRef(p));
            if(cd->ms && now - cd->ms < DBY_CD_MS) continue;

            uint8_t* in = *(uint8_t**)((uint8_t*)p + 0x440);
            void* t = TaskNew(0x80);
            if(in && t) {
                DriveByC(t, self, nullptr, 100.0f, 90, 4, s != 1);
                SetTask(in + 4, t, 3, false);
                cd->ms = now;
            }
        }
    }
}

#define SYM(v, t, n) if(!(v = (t)aml->GetSym(h, n))) return
extern "C" void OnModLoad()
{
    void* h = aml->GetLibHandle("libGTASA.so"); if(!h) return;
    SYM(IsAlive, Bool1_t, "_ZNK4CPed7IsAliveEv");
    SYM(InGroup, Bool1_t, "_ZN10CPedGroups16IsInPlayersGroupEPK4CPed");
    SYM(GetPedRef, GetRef_t, "_ZN6CPools9GetPedRefEP4CPed");
    SYM(LineOfSightClear, Los_t, "_ZN6CWorld21GetIsLineOfSightClearERK7CVectorS2_bbbbbbb");
    SYM(TaskNew, TaskNew_t, "_ZN5CTasknwEj");
    SYM(DriveByC, DriveBy_t, "_ZN22CTaskSimpleGangDriveByC1EP7CEntityPK7CVectorfaab");
    SYM(SetTask, SetTask_t, "_ZN12CTaskManager7SetTaskEP5CTaskib");
    SYM(g_timeMs, uint32_t*, "_ZN6CTimer22m_snTimeInMillisecondsE");
    SYM(g_vehPool, uint8_t**, "_ZN6CPools15ms_pVehiclePoolE");
    uint32_t vt = (uint32_t)aml->GetSym(h, "_ZTV11CAutomobile");
    if(!vt) return; g_vtAuto = vt + 8;

    HOOKSYM(PlayerPed_ProcessControl, h, "_ZN10CPlayerPed14ProcessControlEv");
    }
