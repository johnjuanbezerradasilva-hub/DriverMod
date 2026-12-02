#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <stdint.h>
#include <math.h>

MYMODCFG(local.drivermode, DriverMode, 1.0, user)

#define SCAN_MS          500
#define TIMEOUT_MS       9000
#define CRUISE_SPEED     22.0f
#define FLEE_SPEED       38.0f
#define DRIVE_STYLE      2
#define ARRIVE_DIST      16.0f
#define MAX_DIST         60.0f
#define DRIVEBY_CD       4000
#define BOARD_RADIUS     40.0f
#define MAXF             8

struct CVector { float x, y, z; };
typedef void*   (*GetPad_t)(int);
typedef uint8_t (*Bool1_t)(void*);
typedef void*   (*GetPedH_t)(int);
typedef int     (*GetRef_t)(void*);
typedef void*   (*Wanted_t)(int);
typedef void*   (*FindTask_t)(void*, int);
typedef void    (*Help_t)(const char*, uint16_t*, bool, bool, bool, unsigned);
typedef void*   (*TaskNew_t)(unsigned);
typedef void*   (*EnterPass_t)(void*, void*, int, bool);
typedef void*   (*Wander_t)(void*, void*, int, float);
typedef void*   (*DrivePt_t)(void*, void*, const CVector*, float, int, int, float, int);
typedef void*   (*DriveBy_t)(void*, void*, const float*, float, int8_t, int8_t, bool);
typedef void    (*AddTask_t)(void*, void*, bool);
typedef void*   (*OutC_t)(void*, void*, int, bool);
typedef void*   (*InDrvC_t)(void*, void*, void*);
typedef void*   (*InPasC_t)(void*, void*, int, void*);
typedef uint8_t (*TaskProc_t)(void*, void*);
typedef void*   (*TaskDtor_t)(void*);

static GetPad_t GetPad; static Bool1_t HornDown, IsAlive, InGroup;
static GetPedH_t GetPedH; static GetRef_t GetPedRef; static Wanted_t FindWanted;
static FindTask_t FindActiveTask; static Help_t SetHelp; static TaskNew_t TaskNew;
static EnterPass_t EnterPassC; static Wander_t WanderC; static DrivePt_t DrivePtC;
static DriveBy_t DriveByC; static AddTask_t AddTask;
static OutC_t OutC; static InDrvC_t InDrvC; static InPasC_t InPasC;
static TaskProc_t OutP, InDrvP, InPasP; static TaskDtor_t OutD, InDrvD, InPasD;
static uint32_t *g_timeMs = nullptr, g_vtAuto = 0;
static uint8_t **g_pedPool = nullptr, *g_radar = nullptr;

static bool g_active = false, g_arrived = false;
static uint8_t* g_veh = nullptr;
static int g_fHandle = 0, g_mode = -1;
static uint32_t g_lastScan = 0, g_lastMsg = 0;
static void* g_lastPlayer = nullptr;
static CVector g_lastWp = {0, 0, 0};
struct Ord { int h, s; uint32_t ms; };
static Ord g_board[MAXF], g_dby[MAXF];

static void Say(const char* txt) {
    uint16_t w[96]; int i = 0;
    for(; txt[i] && i < 95; ++i) w[i] = (uint16_t)(uint8_t)txt[i];
    w[i] = 0; SetHelp("DRVMD", w, true, false, false, 3000);
}
static void GetPos(void* e, float* o) {
    uint8_t* m = *(uint8_t**)((uint8_t*)e + 0x14);
    const float* p = m ? (const float*)(m + 0x30) : (const float*)((uint8_t*)e + 4);
    o[0] = p[0]; o[1] = p[1]; o[2] = p[2];
}
static inline void* Drv(uint8_t* v) { return *(void**)(v + 0x464); }
static inline void* Pas(uint8_t* v, int i) { return *(void**)(v + 0x468 + 4*i); }
static inline uint8_t* Veh(void* p) { return *(uint8_t**)((uint8_t*)p + 0x590); }
static inline void* Intel(void* p) { return *(void**)((uint8_t*)p + 0x440); }

static void WarpOut(void* p, void* v) { alignas(8) uint8_t b[0x80]; OutC(b, v, 0, false); OutP(b, p); OutD(b); }
static void WarpDrv(void* p, void* v) { alignas(8) uint8_t b[0x80]; InDrvC(b, v, nullptr); InDrvP(b, p); InDrvD(b); }
static void WarpPas(void* p, void* v, int s) { alignas(8) uint8_t b[0x80]; InPasC(b, v, s, nullptr); InPasP(b, p); InPasD(b); }

static bool GiveTask(void* p, void* t) { void* in = Intel(p); if(!in || !t) return false; AddTask(in, t, false); return true; }
static bool GetWp(CVector* o) {
    for(int i = 0; i < 250; ++i) {
        uint8_t* tr = g_radar + i * 0x28;
        if(tr[0x24] == 41) { const float* p = (const float*)(tr + 0x08); o->x = p[0]; o->y = p[1]; o->z = p[2]; return true; }
    }
    return false;
}
static int FreeSeat(uint8_t* v, uint32_t now) {
    unsigned res = 0;
    for(int i = 0; i < MAXF; ++i) if(g_board[i].h && now - g_board[i].ms < TIMEOUT_MS) res |= 1u << g_board[i].s;
    for(int s = 0; s < 3; ++s) if(!Pas(v, s) && !(res & (1u << s))) return s;
    return -1;
}
static Ord* FindOrd(Ord* a, int h) {
    for(int i = 0; i < MAXF; ++i) if(a[i].h == h) return &a[i];
    for(int i = 0; i < MAXF; ++i) if(!a[i].h) { a[i].h = h; a[i].ms = 0; a[i].s = 0; return &a[i]; }
    return &a[0];
}
static void ResetAll() {
    g_active = false; g_veh = nullptr; g_fHandle = 0; g_mode = -1; g_arrived = false;
    for(int i = 0; i < MAXF; ++i) g_board[i].h = g_dby[i].h = 0;
}
static bool WantsKill(uint8_t* ped, void* pl) {
    uint8_t* in = (uint8_t*)Intel(ped); if(!in) return false;
    int tp[2] = {1000, 1028};
    for(int i = 0; i < 2; ++i) {
        uint8_t* t = (uint8_t*)FindActiveTask(in + 4, tp[i]);
        if(t && *(void**)(t + 0x10) == pl) return true;
    }
    return false;
}
static bool SideOk(const float* me, const float* p, const float* R, const float* F, bool hR, bool hL, int* sd) {
    *sd = 0; if(!R || !F) return true;
    float dx = p[0] - me[0], dy = p[1] - me[1], lat = dx*R[0] + dy*R[1], fwd = dx*F[0] + dy*F[1];
    if(fabsf(fwd) > fabsf(lat)) return false;
    *sd = (lat > 0.0f) ? 1 : -1;
    return (*sd > 0) ? hR : hL;
}

DECL_HOOKv(PlayerPed_ProcessControl, void* self)
{
    PlayerPed_ProcessControl(self);
    uint8_t* ped = (uint8_t*)self; uint32_t now = *g_timeMs;
    if(self != g_lastPlayer || now < g_lastScan) { g_lastPlayer = self; g_lastScan = now; ResetAll(); return; }

    if(!g_active) {
        void* pad = GetPad(0);
        if(pad && HornDown(pad) && now - g_lastMsg > 1500) {
            g_lastMsg = now; uint8_t* v = Veh(ped);
            if(!v || Drv(v) != self || *(uint32_t*)v != g_vtAuto) { Say("Dirija um carro com um seguidor."); return; }
            void* f = nullptr; int sf = 0;
            for(int i = 0; i < 3; ++i) { void* p = Pas(v, i); if(p && p != self && IsAlive(p) && InGroup(p)) { f = p; sf = i; break; } }
            if(!f) { Say("Nenhum seguidor no carro."); return; }
            WarpOut(self, v); WarpOut(f, v); WarpDrv(f, v); WarpPas(self, v, sf);
            if(Drv(v) == f && Veh(self) == v) {
                g_active = true; g_veh = v; g_fHandle = GetPedRef(f); g_mode = -1; g_arrived = false; g_lastScan = 0;
                Say("Seguidor dirigindo! Voce e passageiro.");
            } else Say("Falha ao trocar de lugar.");
        }
        return;
    }

    if(now - g_lastScan < SCAN_MS) return;
    g_lastScan = now;
    uint8_t* F = (uint8_t*)GetPedH(g_fHandle);
    if(!F || !IsAlive(F) || Veh(ped) != g_veh || Drv(g_veh) != F) { ResetAll(); Say("Modo motorista encerrado."); return; }

    uint8_t* w = (uint8_t*)FindWanted(-1);
    bool chasing = w && (*(int*)(w + 0x2C) > 0);
    CVector wp; bool hasWp = (!chasing) && GetWp(&wp);
    if(hasWp) {
        if(fabsf(wp.x - g_lastWp.x) > 5.0f || fabsf(wp.y - g_lastWp.y) > 5.0f) g_arrived = false;
        float me[3]; GetPos(g_veh, me);
        float dx = wp.x - me[0], dy = wp.y - me[1];
        if(dx*dx + dy*dy <= ARRIVE_DIST*ARRIVE_DIST) {
            if(!g_arrived) { g_arrived = true; Say("Chegamos ao destino!"); g_lastMsg = now; }
            hasWp = false;
        }
    } else g_arrived = false;

    int dm = chasing ? 1 : (hasWp ? 2 : 0);
    bool wpChg = (dm == 2) && (fabsf(wp.x - g_lastWp.x) > 5.0f || fabsf(wp.y - g_lastWp.y) > 5.0f);
    if(dm != g_mode || wpChg) {
        void* t = TaskNew(0x90);
        if(t) {
            if(dm == 2) DrivePtC(t, g_veh, &wp, CRUISE_SPEED, 0, 0, 8.0f, DRIVE_STYLE);
            else WanderC(t, g_veh, DRIVE_STYLE, dm == 1 ? FLEE_SPEED : CRUISE_SPEED);
            if(GiveTask(F, t)) {
                g_mode = dm; if(dm == 2) g_lastWp = wp;
                if(now - g_lastMsg > 1500) {
                    Say(dm == 1 ? "Policia! Motorista fugindo!" : (dm == 2 ? "Indo para o marcador." : "Dirigindo tranquilo."));
                    g_lastMsg = now;
                }
            }
        }
    }

    uint8_t* pool = g_pedPool ? *g_pedPool : nullptr;
    if(pool) {
        uint8_t* obj = *(uint8_t**)pool, *flg = *(uint8_t**)(pool + 4); int sz = *(int*)(pool + 8);
        if(obj && flg && sz > 0) {
            if(sz > 140) sz = 140;
            float me[3]; GetPos(self, me);
            for(int i = 0; i < sz; ++i) {
                if(flg[i] & 0x80) continue;
                uint8_t* p = obj + (size_t)i * 0x7CC;
                if(p == ped || p == F || Veh(p) || !IsAlive(p) || !InGroup(p)) continue;
                float q[3]; GetPos(p, q); float dx = q[0]-me[0], dy = q[1]-me[1];
                if(dx*dx + dy*dy > BOARD_RADIUS*BOARD_RADIUS) continue;
                Ord* o = FindOrd(g_board, GetPedRef(p));
                if(now - o->ms < TIMEOUT_MS) continue;
                int s = FreeSeat(g_veh, now); if(s < 0) continue;
                void* t = TaskNew(0x80);
                if(t && (EnterPassC(t, g_veh, s, false), GiveTask(p, t))) { o->s = s; o->ms = now; }
            }
        }
    }

    void* mem[3]; int ms[3], nm = 0; bool hR = false, hL = false;
    for(int i = 0; i < 3; ++i) {
        void* p = Pas(g_veh, i);
        if(p && p != self && IsAlive(p) && InGroup(p)) { mem[nm] = p; ms[nm] = (i == 1) ? -1 : 1; (ms[nm] > 0 ? hR : hL) = true; ++nm; }
    }
    if(nm > 0) {
        float me[3]; GetPos(self, me);
        uint8_t* vm = *(uint8_t**)(g_veh + 0x14);
        const float* R = vm ? (const float*)vm : nullptr;
        const float* Fw = vm ? (const float*)(vm + 0x10) : nullptr;
        void* best = nullptr; float bd2 = MAX_DIST*MAX_DIST; int bsd = 0;
        if(w) for(int i = 0; i < 10; ++i) {
            uint8_t* c = *(uint8_t**)(w + 0x1F4 + 4*i);
            if(!c || (uintptr_t)c < 0x10000 || !IsAlive(c)) continue;
            float q[3]; GetPos(c, q); float dx = q[0]-me[0], dy = q[1]-me[1], dz = q[2]-me[2], d2 = dx*dx+dy*dy+dz*dz; int sd;
            if(d2 < bd2 && SideOk(me, q, R, Fw, hR, hL, &sd)) { bd2 = d2; best = c; bsd = sd; }
        }
        if(pool) {
            uint8_t* obj = *(uint8_t**)pool, *flg = *(uint8_t**)(pool + 4); int sz = *(int*)(pool + 8);
            if(obj && flg && sz > 0) {
                if(sz > 140) sz = 140;
                for(int i = 0; i < sz; ++i) {
                    if(flg[i] & 0x80) continue;
                    uint8_t* p = obj + (size_t)i * 0x7CC;
                    if(p == ped || !IsAlive(p) || InGroup(p) || !WantsKill(p, self)) continue;
                    float q[3]; GetPos(p, q); float dx = q[0]-me[0], dy = q[1]-me[1], dz = q[2]-me[2], d2 = dx*dx+dy*dy+dz*dz; int sd;
                    if(d2 < bd2 && SideOk(me, q, R, Fw, hR, hL, &sd)) { bd2 = d2; best = p; bsd = sd; }
                }
            }
        }
        if(best) for(int k = 0; k < nm; ++k) {
            if(bsd && ms[k] != bsd) continue;
            Ord* o = FindOrd(g_dby, GetPedRef(mem[k]));
            if(now - o->ms < DRIVEBY_CD) continue;
            void* t = TaskNew(0x80);
            if(t && (DriveByC(t, best, nullptr, 100.0f, 90, 4, ms[k] > 0), GiveTask(mem[k], t))) o->ms = now;
        }
    }
}

#define SYM(v, t, n) if(!(v = (t)aml->GetSym(h, n))) return
extern "C" void OnModLoad()
{
    void* h = aml->GetLibHandle("libGTASA.so"); if(!h) return;
    SYM(GetPad, GetPad_t, "_ZN4CPad6GetPadEi");
    SYM(HornDown, Bool1_t, "_ZN4CPad12HornJustDownEv");
    SYM(IsAlive, Bool1_t, "_ZNK4CPed7IsAliveEv");
    SYM(InGroup, Bool1_t, "_ZN10CPedGroups16IsInPlayersGroupEPK4CPed");
    SYM(GetPedRef, GetRef_t, "_ZN6CPools9GetPedRefEP4CPed");
    SYM(SetHelp, Help_t, "_ZN4CHud14SetHelpMessageEPKcPtbbbj");
    SYM(g_timeMs, uint32_t*, "_ZN6CTimer22m_snTimeInMillisecondsE");
    SYM(g_pedPool, uint8_t**, "_ZN6CPools11ms_pPedPoolE");
    SYM(g_radar, uint8_t*, "_ZN6CRadar13ms_RadarTraceE");
    uint32_t vt = (uint32_t)aml->GetSym(h, "_ZTV11CAutomobile");
    if(!vt) return; g_vtAuto = vt + 8;
    SYM(GetPedH, GetPedH_t, "_ZN6CPools6GetPedEi");
    SYM(FindWanted, Wanted_t, "_Z16FindPlayerWantedi");
    SYM(TaskNew, TaskNew_t, "_ZN5CTasknwEj");
    SYM(EnterPassC, EnterPass_t, "_ZN31CTaskComplexEnterCarAsPassengerC1EP8CVehicleib");
    SYM(WanderC, Wander_t, "_ZN26CTaskComplexCarDriveWanderC1EP8CVehicleif");
    SYM(DrivePtC, DrivePt_t, "_ZN24CTaskComplexDriveToPointC1EP8CVehicleRK7CVectorfiifi");
    SYM(AddTask, AddTask_t, "_ZN16CPedIntelligence26AddTaskPrimaryMaybeInGroupEP5CTaskb");
    SYM(DriveByC, DriveBy_t, "_ZN22CTaskSimpleGangDriveByC1EP7CEntityPK7CVectorfaab");
    SYM(FindActiveTask, FindTask_t, "_ZNK12CTaskManager20FindActiveTaskByTypeEi");
    SYM(OutC, OutC_t, "_ZN23CTaskSimpleCarSetPedOutC1EP8CVehicleib");
    SYM(OutP, TaskProc_t, "_ZN23CTaskSimpleCarSetPedOut10ProcessPedEP4CPed");
    SYM(OutD, TaskDtor_t, "_ZN23CTaskSimpleCarSetPedOutD1Ev");
    SYM(InDrvC, InDrvC_t, "_ZN30CTaskSimpleCarSetPedInAsDriverC1EP8CVehicleP28CTaskUtilityLineUpPedWithCar");
    SYM(InDrvP, TaskProc_t, "_ZN30CTaskSimpleCarSetPedInAsDriver10ProcessPedEP4CPed");
    SYM(InDrvD, TaskDtor_t, "_ZN30CTaskSimpleCarSetPedInAsDriverD1Ev");
    SYM(InPasC, InPasC_t, "_ZN33CTaskSimpleCarSetPedInAsPassengerC1EP8CVehicleiP28CTaskUtilityLineUpPedWithCar");
    SYM(InPasP, TaskProc_t, "_ZN33CTaskSimpleCarSetPedInAsPassenger10ProcessPedEP4CPed");
    SYM(InPasD, TaskDtor_t, "_ZN33CTaskSimpleCarSetPedInAsPassengerD1Ev");
    HOOKSYM(PlayerPed_ProcessControl, h, "_ZN10CPlayerPed14ProcessControlEv");
}
