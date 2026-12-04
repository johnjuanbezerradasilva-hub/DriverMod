#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <stdint.h>

MYMODCFG(local.chaoscriminals, ChaosCriminals, 1.0, user)

#define MAX_THIEVES    8
#define SCAN_MS        800
#define STEAL_CHANCE   55
#define SEARCH_RADIUS  35.0f
#define FLEE_SPEED     34.0f
#define THIEF_TOUT_MS  16000

struct CVector { float x, y, z; };
typedef uint8_t (*Bool1_t)(void*);
typedef int     (*GetRef_t)(void*);
typedef void*   (*GetEnt_t)(int);
typedef void*   (*TaskNew_t)(unsigned);
typedef void*   (*EnterDrv_t)(void*, void*);
typedef void*   (*EnterPas_t)(void*, void*, int, bool);
typedef void*   (*Wander_t)(void*, void*, int, float);
typedef void    (*SetTask_t)(void*, void*, int, bool);

static Bool1_t IsAlive, InGroup;
static GetRef_t GetPedRef, GetVehRef;
static GetEnt_t GetPedH, GetVehH;
static TaskNew_t TaskNew;
static EnterDrv_t EnterDrvC;
static EnterPas_t EnterPasC;
static Wander_t WanderC;
static SetTask_t SetTask;
static uint32_t *g_timeMs = nullptr, g_vtAuto = 0, g_vtBike = 0;
static uint8_t **g_pedPool = nullptr, **g_vehPool = nullptr;

static void* g_lastPlayer = nullptr;
static uint32_t g_lastScan = 0, g_prevT = 0;

struct Thief { int pedRef, vehRef, seat; uint32_t waitMs, endMs; bool driving; };
static Thief g_th[MAX_THIEVES];

static void GetPos(void* e, CVector* o) {
    uint8_t* m = *(uint8_t**)((uint8_t*)e + 0x14);
    const float* p = m ? (const float*)(m + 0x30) : (const float*)((uint8_t*)e + 4);
    o->x = p[0]; o->y = p[1]; o->z = p[2];
}
static inline int PedType(void* p) { return *(int*)((uint8_t*)p + 0x59C); }
static inline bool IsGang(int pt) { return pt >= 7 && pt <= 16; }
static inline void* Drv(void* v) { return *(void**)((uint8_t*)v + 0x464); }
static inline void* Pas(void* v, int i) { return *(void**)((uint8_t*)v + 0x468 + 4*i); }
static inline uint8_t* Veh(void* p) { return *(uint8_t**)((uint8_t*)p + 0x590); }
static inline uint8_t* Intel(void* p) { return *(uint8_t**)((uint8_t*)p + 0x440); }
static inline uint8_t MaxPass(void* v) { return *(uint8_t*)((uint8_t*)v + 0x48C); }
static void GivePrimary(void* p, void* t) { uint8_t* in = Intel(p); if(in && t) SetTask(in + 4, t, 3, false); }

static bool IsTargetedCar(int vRef) {
    for(int i = 0; i < MAX_THIEVES; ++i)
        if(g_th[i].pedRef && g_th[i].vehRef == vRef) return true;
    return false;
}
static bool IsActiveThief(int pRef) {
    for(int i = 0; i < MAX_THIEVES; ++i)
        if(g_th[i].pedRef == pRef) return true;
    return false;
}

static uint8_t* FindTargetVehicle(const CVector& pos, bool need4Door) {
    uint8_t* vp = g_vehPool ? *g_vehPool : nullptr; if(!vp) return nullptr;
    uint8_t *obj = *(uint8_t**)vp, *flg = *(uint8_t**)(vp + 4); int sz = *(int*)(vp + 8);
    if(!obj || !flg || sz <= 0) return nullptr; if(sz > 110) sz = 110;

    uint8_t* best = nullptr; float bd2 = SEARCH_RADIUS * SEARCH_RADIUS;
    for(int i = 0; i < sz; ++i) {
        if(flg[i] & 0x80) continue;
        uint8_t* v = obj + (size_t)i * 0xA2C;
        uint32_t vt = *(uint32_t*)v;
        if(need4Door) {
            if(vt != g_vtAuto || MaxPass(v) < 3) continue;
        } else {
            if(vt != g_vtAuto && vt != g_vtBike) continue;
        }
        if(IsTargetedCar(GetVehRef(v))) continue;
        float* vel = (float*)(v + 0x44);
        if(vel[0]*vel[0] + vel[1]*vel[1] > 0.25f) continue;

        CVector q; GetPos(v, &q);
        float dx = q.x-pos.x, dy = q.y-pos.y, dz = q.z-pos.z, d2 = dx*dx+dy*dy+dz*dz;
        if(d2 < bd2) { bd2 = d2; best = v; }
    }
    return best;
}

static bool AddThief(int pRef, int vRef, int seat, uint32_t now) {
    for(int k = 0; k < MAX_THIEVES; ++k) {
        if(!g_th[k].pedRef) { g_th[k] = {pRef, vRef, seat, 0, now + THIEF_TOUT_MS, false}; return true; }
    }
    return false;
}

DECL_HOOKv(PlayerPed_ProcessControl, void* self)
{
    PlayerPed_ProcessControl(self);
    uint32_t now = *g_timeMs;
    if(self != g_lastPlayer || now < g_prevT) {
        g_lastPlayer = self; g_prevT = now; g_lastScan = now;
        for(int i = 0; i < MAX_THIEVES; ++i) g_th[i].pedRef = 0;
        return;
    }
    g_prevT = now;
    if(now - g_lastScan < SCAN_MS || !g_pedPool || !*g_pedPool) return;
    g_lastScan = now;

    int activeCount = 0;
    for(int i = 0; i < MAX_THIEVES; ++i) {
        Thief& th = g_th[i];
        if(!th.pedRef) continue;
        void* p = GetPedH(th.pedRef);
        void* v = GetVehH(th.vehRef);
        if(!p || !v || !IsAlive(p) || now >= th.endMs) { th.pedRef = 0; continue; }
        ++activeCount;
        if(th.seat == -1 && !th.driving && Veh(p) == v && Drv(v) == p) {
            if(!th.waitMs) th.waitMs = now + 3500;
            bool matesReady = true;
            for(int m = 0; m < MAX_THIEVES; ++m) {
                if(g_th[m].pedRef && g_th[m].vehRef == th.vehRef && g_th[m].seat >= 0) {
                    void* mp = GetPedH(g_th[m].pedRef);
                    if(mp && IsAlive(mp) && Veh(mp) != v) { matesReady = false; break; }
                }
            }
            if(matesReady || now >= th.waitMs) {
                th.driving = true;
                void* wt = TaskNew(0x80);
                if(wt) { WanderC(wt, v, 2, FLEE_SPEED); GivePrimary(p, wt); }
            }
        }
    }
    if(activeCount >= MAX_THIEVES) return;

    uint8_t *pp = *g_pedPool, *obj = *(uint8_t**)pp, *flg = *(uint8_t**)(pp + 4); int sz = *(int*)(pp + 8);
    if(!obj || !flg || sz <= 0) return; if(sz > 140) sz = 140;

    for(int i = 0; i < sz && activeCount < MAX_THIEVES; ++i) {
        if(flg[i] & 0x80) continue;
        uint8_t* p = obj + (size_t)i * 0x7CC;
        if(p == self || Veh(p) || !IsAlive(p) || InGroup(p)) continue;
        int pt = PedType(p);
        if(pt == 6) continue;

        int pRef = GetPedRef(p);
        if(IsActiveThief(pRef)) continue;
        if(((now ^ (uint32_t)pRef ^ (uint32_t)i) % 100) >= STEAL_CHANCE) continue;

        CVector pPos; GetPos(p, &pPos);

        // Verifica se ha um grupo de >= 4 membros da mesma gangue juntos
        uint8_t* mates[3] = {nullptr, nullptr, nullptr};
        int nMates = 0;
        if(IsGang(pt)) {
            for(int j = 0; j < sz && nMates < 3; ++j) {
                if(j == i || (flg[j] & 0x80)) continue;
                uint8_t* q = obj + (size_t)j * 0x7CC;
                if(q == self || Veh(q) || !IsAlive(q) || InGroup(q) || PedType(q) != pt) continue;
                if(IsActiveThief(GetPedRef(q))) continue;
                CVector qPos; GetPos(q, &qPos);
                float dx = qPos.x-pPos.x, dy = qPos.y-pPos.y, dz = qPos.z-pPos.z;
                if(dx*dx + dy*dy + dz*dz <= 625.0f) mates[nMates++] = q;
            }
        }

        bool squadSteal = (nMates == 3) && (activeCount + 4 <= MAX_THIEVES);
        uint8_t* car = FindTargetVehicle(pPos, squadSteal);
        if(!car && squadSteal) { squadSteal = false; car = FindTargetVehicle(pPos, false); }
        if(!car) continue;

        int vRef = GetVehRef(car);
        void* t = TaskNew(0x80);
        if(t && AddThief(pRef, vRef, -1, now)) {
            EnterDrvC(t, car); GivePrimary(p, t); ++activeCount;
            if(squadSteal) {
                for(int s = 0; s < 3; ++s) {
                    void* ptTask = TaskNew(0x80);
                    if(ptTask && AddThief(GetPedRef(mates[s]), vRef, s, now)) {
                        EnterPasC(ptTask, car, s, false); GivePrimary(mates[s], ptTask); ++activeCount;
                    }
                }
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
    SYM(GetVehRef, GetRef_t, "_ZN6CPools13GetVehicleRefEP8CVehicle");
    SYM(GetPedH, GetEnt_t, "_ZN6CPools6GetPedEi");
    SYM(GetVehH, GetEnt_t, "_ZN6CPools10GetVehicleEi");
    SYM(TaskNew, TaskNew_t, "_ZN5CTasknwEj");
    SYM(EnterDrvC, EnterDrv_t, "_ZN28CTaskComplexEnterCarAsDriverC1EP8CVehicle");
    SYM(EnterPasC, EnterPas_t, "_ZN31CTaskComplexEnterCarAsPassengerC1EP8CVehicleib");
    SYM(WanderC, Wander_t, "_ZN26CTaskComplexCarDriveWanderC1EP8CVehicleif");
    SYM(SetTask, SetTask_t, "_ZN12CTaskManager7SetTaskEP5CTaskib");
    SYM(g_timeMs, uint32_t*, "_ZN6CTimer22m_snTimeInMillisecondsE");
    SYM(g_pedPool, uint8_t**, "_ZN6CPools11ms_pPedPoolE");
    SYM(g_vehPool, uint8_t**, "_ZN6CPools15ms_pVehiclePoolE");
    uint32_t vtA = (uint32_t)aml->GetSym(h, "_ZTV11CAutomobile");
    uint32_t vtB = (uint32_t)aml->GetSym(h, "_ZTV5CBike");
    if(!vtA || !vtB) return; g_vtAuto = vtA + 8; g_vtBike = vtB + 8;

    HOOKSYM(PlayerPed_ProcessControl, h, "_ZN10CPlayerPed14ProcessControlEv");
    }
