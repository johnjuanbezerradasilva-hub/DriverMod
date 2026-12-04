#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <stdint.h>

MYMODCFG(local.chaoscriminals, ChaosCriminals, 1.0, user)

#define MAX_THIEVES    4
#define SCAN_MS        900
#define STEAL_CHANCE   30   // % por tentativa quando ha veiculo perto
#define SEARCH_RADIUS  30.0f
#define FLEE_SPEED     34.0f
#define THIEF_TOUT_MS  14000

struct CVector { float x, y, z; };
typedef uint8_t (*Bool1_t)(void*);
typedef int     (*GetRef_t)(void*);
typedef void*   (*GetEnt_t)(int);
typedef void*   (*TaskNew_t)(unsigned);
typedef void*   (*EnterDrv_t)(void*, void*);
typedef void*   (*Wander_t)(void*, void*, int, float);
typedef void    (*SetTask_t)(void*, void*, int, bool);

static Bool1_t IsAlive, InGroup;
static GetRef_t GetPedRef, GetVehRef;
static GetEnt_t GetPedH, GetVehH;
static TaskNew_t TaskNew;
static EnterDrv_t EnterDrvC;
static Wander_t WanderC;
static SetTask_t SetTask;
static uint32_t *g_timeMs = nullptr, g_vtAuto = 0, g_vtBike = 0;
static uint8_t **g_pedPool = nullptr, **g_vehPool = nullptr;

static void* g_lastPlayer = nullptr;
static uint32_t g_lastScan = 0, g_prevT = 0;

struct Thief { int pedRef, vehRef; uint32_t endMs; bool driving; };
static Thief g_th[MAX_THIEVES];

static void GetPos(void* e, CVector* o) {
    uint8_t* m = *(uint8_t**)((uint8_t*)e + 0x14);
    const float* p = m ? (const float*)(m + 0x30) : (const float*)((uint8_t*)e + 4);
    o->x = p[0]; o->y = p[1]; o->z = p[2];
}
static inline int PedType(void* p) { return *(int*)((uint8_t*)p + 0x59C); }
static inline void* Drv(uint8_t* v) { return *(void**)(v + 0x464); }
static inline uint8_t* Veh(void* p) { return *(uint8_t**)((uint8_t*)p + 0x590); }
static inline uint8_t* Intel(void* p) { return *(uint8_t**)((uint8_t*)p + 0x440); }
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

static uint8_t* FindTargetVehicle(const CVector& pos) {
    uint8_t* vp = g_vehPool ? *g_vehPool : nullptr; if(!vp) return nullptr;
    uint8_t *obj = *(uint8_t**)vp, *flg = *(uint8_t**)(vp + 4); int sz = *(int*)(vp + 8);
    if(!obj || !flg || sz <= 0) return nullptr; if(sz > 110) sz = 110;

    uint8_t* best = nullptr; float bd2 = SEARCH_RADIUS * SEARCH_RADIUS;
    for(int i = 0; i < sz; ++i) {
        if(flg[i] & 0x80) continue;
        uint8_t* v = obj + (size_t)i * 0xA2C;
        uint32_t vt = *(uint32_t*)v;
        if(vt != g_vtAuto && vt != g_vtBike) continue;
        if(IsTargetedCar(GetVehRef(v))) continue;
        // Nao tenta roubar carro andando rapido demais (> 14 m/s)
        float* vel = (float*)(v + 0x44);
        if(vel[0]*vel[0] + vel[1]*vel[1] > 0.25f) continue;

        CVector q; GetPos(v, &q);
        float dx = q.x-pos.x, dy = q.y-pos.y, dz = q.z-pos.z, d2 = dx*dx+dy*dy+dz*dz;
        if(d2 < bd2) { bd2 = d2; best = v; }
    }
    return best;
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

    // 1) Atualiza ladroes ativos: se assumiu o volante, foge acelerando
    int activeCount = 0;
    for(int i = 0; i < MAX_THIEVES; ++i) {
        Thief& th = g_th[i];
        if(!th.pedRef) continue;
        void* p = GetPedH(th.pedRef);
        void* v = GetVehH(th.vehRef);
        if(!p || !v || !IsAlive(p) || now >= th.endMs) { th.pedRef = 0; continue; }
        ++activeCount;
        if(!th.driving && Veh(p) == v && Drv(v) == p) {
            th.driving = true;
            void* wt = TaskNew(0x80);
            if(wt) { WanderC(wt, v, 2, FLEE_SPEED); GivePrimary(p, wt); }
        }
    }
    if(activeCount >= MAX_THIEVES) return;

    // 2) Escolhe NPCs a pe para roubar carros (do CJ ou de outros NPCs)
    uint8_t *pp = *g_pedPool, *obj = *(uint8_t**)pp, *flg = *(uint8_t**)(pp + 4); int sz = *(int*)(pp + 8);
    if(!obj || !flg || sz <= 0) return; if(sz > 140) sz = 140;

    for(int i = 0; i < sz && activeCount < MAX_THIEVES; ++i) {
        if(flg[i] & 0x80) continue;
        uint8_t* p = obj + (size_t)i * 0x7CC;
        if(p == self || Veh(p) || !IsAlive(p) || InGroup(p)) continue;
        int pt = PedType(p);
        if(pt == 6) continue; // ignora policiais

        int pRef = GetPedRef(p);
        if(IsActiveThief(pRef)) continue;
        if(((now ^ (uint32_t)pRef ^ (uint32_t)i) % 100) >= STEAL_CHANCE) continue;

        CVector pPos; GetPos(p, &pPos);
        uint8_t* car = FindTargetVehicle(pPos);
        if(!car) continue;

        for(int k = 0; k < MAX_THIEVES; ++k) {
            if(!g_th[k].pedRef) {
                void* t = TaskNew(0x80);
                if(t) {
                    EnterDrvC(t, car);
                    GivePrimary(p, t);
                    g_th[k] = {pRef, GetVehRef(car), now + THIEF_TOUT_MS, false};
                    ++activeCount;
                }
                break;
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
