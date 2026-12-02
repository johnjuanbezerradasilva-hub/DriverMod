#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>

MYMODCFG(local.drivermode, DriverMode, 1.0, user)

// ===================== AJUSTES =====================
// COMO USAR: dirigindo um carro com pelo menos 1 seguidor recrutado dentro, BUZINE.
// - Sem procurado + marcador no mapa -> motorista vai ate o destino marcado
// - Sem procurado + sem marcador    -> motorista passeia pela cidade
// - Com procurado (policia atras)   -> motorista ignora marcador e foge rapido
// - Passageiros recrutados fazem drive-by na policia e em quem tentar matar voce
// - Voce vai de passageiro e pode atirar normalmente do carro (SMG / drive-by)
#define SCAN_MS           500
#define STATE_TIMEOUT_MS  9000
#define CRUISE_SPEED      22.0f
#define FLEE_SPEED        38.0f
#define DRIVE_STYLE       2
#define WAYPOINT_RADIUS   8.0f
#define ARRIVE_DIST       16.0f
#define MAX_DIST          60.0f
#define SIDE_RATIO        1.0f
#define DRIVEBY_COOLDOWN  4000
#define BOARD_RADIUS      40.0f
// ===================================================

#define TASK_KILL_PED_ON_FOOT          1000
#define TASK_KILL_PED_ON_FOOT_STEALTH  1028
#define RADAR_SPRITE_WAYPOINT          41
#define MAX_RADAR_TRACES               250
#define RADAR_TRACE_SIZE               0x28
#define MAXF                           8

struct CVector { float x, y, z; };

typedef void*   (*GetPad_t)(int);
typedef uint8_t (*HornJustDown_t)(void* pad);
typedef uint8_t (*IsAlive_t)(void* ped);
typedef uint8_t (*IsInPlayersGroup_t)(void* ped);
typedef void*   (*GetPedH_t)(int handle);
typedef int     (*GetPedRef_t)(void*);
typedef void*   (*FindPlayerWanted_t)(int);
typedef void*   (*FindActiveTask_t)(void* taskMgr, int type);
typedef void    (*Help_t)(const char*, uint16_t*, bool, bool, bool, unsigned);
typedef void*   (*TaskNew_t)(unsigned);
typedef void*   (*LeaveCar_t)(void* self, void* veh, int door, int delay, bool sensible, bool force);
typedef void*   (*Shuffle_t)(void* self, void* veh);
typedef void*   (*EnterPassenger_t)(void* self, void* veh, int seat, bool carryOn);
typedef void*   (*Wander_t)(void* self, void* veh, int style, float speed);
typedef void*   (*DriveToPoint_t)(void* self, void* veh, const CVector* target, float speed, int modelIndex, int unused, float radius, int style);
typedef void*   (*DriveBy_t)(void* self, void* target, const float* pos, float abortRange, int8_t freq, int8_t style, bool rhs);
typedef void    (*AddTask_t)(void* intelligence, void* task, bool);

static GetPad_t           GetPad = nullptr;
static HornJustDown_t     HornJustDown = nullptr;
static IsAlive_t          IsAlive = nullptr;
static IsInPlayersGroup_t IsInPlayersGroup = nullptr;
static GetPedH_t          GetPedByHandle = nullptr;
static GetPedRef_t        GetPedRef = nullptr;
static FindPlayerWanted_t FindPlayerWanted = nullptr;
static FindActiveTask_t   FindActiveTaskByType = nullptr;
static Help_t             SetHelpMessage = nullptr;
static TaskNew_t          TaskNew = nullptr;
static LeaveCar_t         LeaveCarCtor = nullptr;
static Shuffle_t          ShuffleCtor = nullptr;
static EnterPassenger_t   EnterPassengerCtor = nullptr;
static Wander_t           WanderCtor = nullptr;
static DriveToPoint_t     DriveToPointCtor = nullptr;
static DriveBy_t          DriveByCtor = nullptr;
static AddTask_t          AddTaskPrimaryMaybeInGroup = nullptr;

static uint32_t*          g_timeMs      = nullptr;
static uint8_t**          g_pedPool     = nullptr;
static uint8_t*           g_radarTraces = nullptr;
static uint32_t           g_vtAuto      = 0;

static int      g_state      = 0;
static uint8_t* g_veh        = nullptr;
static int      g_fHandle    = 0;
static uint32_t g_stateMs    = 0;
static uint32_t g_lastScan   = 0;
static uint32_t g_lastMsg    = 0;
static void*    g_lastPlayer = nullptr;

// Modo atual de direcao do motorista: -1 = nenhum, 0 = passeio, 1 = fuga, 2 = destino do mapa
static int      g_driveMode  = -1;
static CVector  g_lastWp     = { 0.0f, 0.0f, 0.0f };
static bool     g_arrivedWp  = false;

struct Ord { int handle; int seat; uint32_t ms; };
static Ord g_board[MAXF];
static Ord g_dby[MAXF];

static void Say(const char* txt)
{
    uint16_t wide[96];
    int i = 0;
    for(; txt[i] && i < 95; ++i) wide[i] = (uint16_t)(uint8_t)txt[i];
    wide[i] = 0;
    SetHelpMessage("DRVMD", wide, true, false, false, 3000);
}

static void GetPos(void* ent, float* out)
{
    uint8_t* e = (uint8_t*)ent;
    uint8_t* m = *(uint8_t**)(e + 0x14);
    const float* p = m ? (const float*)(m + 0x30) : (const float*)(e + 4);
    out[0] = p[0]; out[1] = p[1]; out[2] = p[2];
}

static inline bool     IsAuto(uint8_t* v)             { return *(uint32_t*)v == g_vtAuto; }
static inline void*    DriverOf(uint8_t* v)           { return *(void**)(v + 0x464); }
static inline void*    PassengerOf(uint8_t* v, int i) { return *(void**)(v + 0x468 + 4 * i); }
static inline uint8_t* VehOf(void* ped)               { return *(uint8_t**)((uint8_t*)ped + 0x590); }

static bool Give(void* ped, void* task)
{
    void* intel = *(void**)((uint8_t*)ped + 0x440);
    if(!intel || !task) return false;
    AddTaskPrimaryMaybeInGroup(intel, task, false);
    return true;
}

static bool GiveLeave(void* ped, uint8_t* veh)
{
    void* t = TaskNew(0x80);
    if(!t) return false;
    LeaveCarCtor(t, veh, 0, 0, true, false);
    return Give(ped, t);
}

static bool GiveShuffle(void* ped, uint8_t* veh)
{
    void* t = TaskNew(0x80);
    if(!t) return false;
    ShuffleCtor(t, veh);
    return Give(ped, t);
}

static bool GiveEnterPass(void* ped, uint8_t* veh, int seat)
{
    void* t = TaskNew(0x80);
    if(!t) return false;
    EnterPassengerCtor(t, veh, seat, false);
    return Give(ped, t);
}

static bool GiveWander(void* ped, uint8_t* veh, float speed)
{
    void* t = TaskNew(0x80);
    if(!t) return false;
    WanderCtor(t, veh, DRIVE_STYLE, speed);
    return Give(ped, t);
}

static bool GiveDriveToPoint(void* ped, uint8_t* veh, const CVector& dst, float speed)
{
    void* t = TaskNew(0x90);
    if(!t) return false;
    DriveToPointCtor(t, veh, &dst, speed, 0, 0, WAYPOINT_RADIUS, DRIVE_STYLE);
    return Give(ped, t);
}

static bool GetMapWaypoint(CVector* out)
{
    if(!g_radarTraces || !out) return false;
    for(int i = 0; i < MAX_RADAR_TRACES; ++i)
    {
        uint8_t* tr = g_radarTraces + i * RADAR_TRACE_SIZE;
        if(tr[0x24] == RADAR_SPRITE_WAYPOINT)
        {
            const float* p = (const float*)(tr + 0x08);
            out->x = p[0];
            out->y = p[1];
            out->z = p[2];
            return true;
        }
    }
    return false;
}

static int FreeSeat(uint8_t* veh, uint32_t now)
{
    unsigned reserved = 0;
    for(int i = 0; i < MAXF; ++i)
        if(g_board[i].handle && now - g_board[i].ms < STATE_TIMEOUT_MS) reserved |= 1u << g_board[i].seat;
    for(int s = 0; s < 3; ++s)
    {
        if(PassengerOf(veh, s)) continue;
        if(reserved & (1u << s)) continue;
        return s;
    }
    return -1;
}

static Ord* FindOrd(Ord* arr, int handle, bool create)
{
    for(int i = 0; i < MAXF; ++i) if(arr[i].handle == handle) return &arr[i];
    if(!create) return nullptr;
    for(int i = 0; i < MAXF; ++i) if(arr[i].handle == 0) { arr[i].handle = handle; arr[i].ms = 0; arr[i].seat = 0; return &arr[i]; }
    return &arr[0];
}

static void ResetAll()
{
    g_state = 0; g_veh = nullptr; g_fHandle = 0;
    g_driveMode = -1; g_arrivedWp = false;
    for(int i = 0; i < MAXF; ++i) { g_board[i].handle = 0; g_dby[i].handle = 0; }
}

static void Abort(const char* why)
{
    ResetAll();
    Say(why);
}

static bool WantsToKill(uint8_t* ped, void* player)
{
    uint8_t* intel = *(uint8_t**)(ped + 0x440);
    if(!intel) return false;
    void* taskMgr = intel + 4;
    static const int types[2] = { TASK_KILL_PED_ON_FOOT, TASK_KILL_PED_ON_FOOT_STEALTH };
    for(int t = 0; t < 2; ++t)
    {
        uint8_t* task = (uint8_t*)FindActiveTaskByType(taskMgr, types[t]);
        if(task && *(void**)(task + 0x10) == player) return true;
    }
    return false;
}

static bool SideOk(const float* me, const float* p, const float* R, const float* F, bool haveRight, bool haveLeft, int* side)
{
    *side = 0;
    if(!R || !F) return true;
    float dx = p[0] - me[0], dy = p[1] - me[1];
    float lat = dx * R[0] + dy * R[1];
    float fwd = dx * F[0] + dy * F[1];
    if(fabsf(fwd) > fabsf(lat) * SIDE_RATIO) return false;
    *side = (lat > 0.0f) ? 1 : -1;
    if(*side > 0 && !haveRight) return false;
    if(*side < 0 && !haveLeft)  return false;
    return true;
}

DECL_HOOKv(PlayerPed_ProcessControl, void* self)
{
    PlayerPed_ProcessControl(self);

    uint8_t* ped = (uint8_t*)self;
    uint32_t now = *g_timeMs;

    if(self != g_lastPlayer || now < g_lastScan)
    {
        g_lastPlayer = self; g_lastScan = now;
        ResetAll();
        return;
    }

    // ---- comando: buzina ----
    if(g_state == 0)
    {
        void* pad = GetPad(0);
        if(pad && HornJustDown(pad) && now - g_lastMsg > 1500)
        {
            g_lastMsg = now;
            uint8_t* v = VehOf(ped);
            if(!v || DriverOf(v) != self || !IsAuto(v)) { Say("Dirija um carro com um seguidor de passageiro."); return; }
            void* f = nullptr;
            for(int i = 0; i < 3; ++i)
            {
                void* p = PassengerOf(v, i);
                if(p && p != self && IsAlive(p) && IsInPlayersGroup(p)) { f = p; break; }
            }
            if(!f) { Say("Nenhum seguidor no carro."); return; }
            g_veh = v; g_fHandle = GetPedRef(f);
            if(GiveLeave(self, v)) { g_state = 1; g_stateMs = now; g_lastScan = now; Say("Trocando de lugar..."); }
            else Say("Nao consegui mandar sair do carro.");
        }
        return;
    }

    if(now - g_lastScan < SCAN_MS) return;
    g_lastScan = now;

    uint8_t* pv = VehOf(ped);
    uint8_t* F = (uint8_t*)GetPedByHandle(g_fHandle);
    if(!F || !IsAlive(F)) { Abort("Seguidor perdido. Cancelado."); return; }
    if(g_state < 4 && now - g_stateMs > STATE_TIMEOUT_MS) { Abort("Troca demorou demais. Cancelado."); return; }

    if(g_state == 1)
    {
        if(!pv) { if(GiveShuffle(F, g_veh)) { g_state = 2; g_stateMs = now; } else Abort("Seguidor nao conseguiu."); }
        return;
    }
    if(g_state == 2)
    {
        if(DriverOf(g_veh) == F)
        {
            int s = FreeSeat(g_veh, now);
            if(s < 0) s = 0;
            if(GiveEnterPass(self, g_veh, s)) { g_state = 3; g_stateMs = now; }
            else Abort("Voce nao conseguiu entrar.");
        }
        return;
    }
    if(g_state == 3)
    {
        if(pv == g_veh && DriverOf(g_veh) == F)
        {
            g_state = 4; g_stateMs = now; g_driveMode = -1; g_arrivedWp = false;
            Say("Seguidor dirigindo. Voce e passageiro.");
        }
        return;
    }

    // ---- estado 4: ativo ----
    if(pv != g_veh || DriverOf(g_veh) != F) { ResetAll(); Say("Modo motorista encerrado."); return; }

    // Verifica nivel de procurado (qualquer estrela > 0 ou policiais em perseguicao)
    void* wanted = FindPlayerWanted(-1);
    uint8_t* w = (uint8_t*)wanted;
    int wantedLevel = w ? *(int*)(w + 0x2C) : 0;
    bool chasing = (wantedLevel > 0);

    CVector wp;
    bool hasWp = (!chasing) && GetMapWaypoint(&wp);

    if(hasWp)
    {
        if(fabsf(wp.x - g_lastWp.x) > 5.0f || fabsf(wp.y - g_lastWp.y) > 5.0f)
        {
            g_arrivedWp = false;
        }
        float me[3]; GetPos(g_veh, me);
        float dx = wp.x - me[0], dy = wp.y - me[1];
        if(dx * dx + dy * dy <= ARRIVE_DIST * ARRIVE_DIST)
        {
            if(!g_arrivedWp)
            {
                g_arrivedWp = true;
                Say("Chegamos ao destino marcado!");
                g_lastMsg = now;
            }
            hasWp = false;
        }
    }
    else
    {
        g_arrivedWp = false;
    }

    // Decide comportamento do motorista:
    // 1 = fugindo da policia (prioridade maxima)
    // 2 = indo para o marcador do mapa
    // 0 = passeando tranquilo
    int desiredMode = chasing ? 1 : (hasWp ? 2 : 0);
    bool wpChanged = (desiredMode == 2) && (fabsf(wp.x - g_lastWp.x) > 5.0f || fabsf(wp.y - g_lastWp.y) > 5.0f);

    if(desiredMode != g_driveMode || wpChanged)
    {
        bool ok = false;
        if(desiredMode == 1)      ok = GiveWander(F, g_veh, FLEE_SPEED);
        else if(desiredMode == 2) ok = GiveDriveToPoint(F, g_veh, wp, CRUISE_SPEED);
        else                      ok = GiveWander(F, g_veh, CRUISE_SPEED);

        if(ok)
        {
            g_driveMode = desiredMode;
            if(desiredMode == 2) g_lastWp = wp;
            if(now - g_lastMsg > 1500)
            {
                if(desiredMode == 1)      Say("Policia! Motorista fugindo!");
                else if(desiredMode == 2) Say("Indo para o destino marcado.");
                else                      Say("Dirigindo tranquilo.");
                g_lastMsg = now;
            }
        }
    }

    // Outros seguidores a pe entram de passageiro
    {
        float me[3]; GetPos(self, me);
        uint8_t* pool = g_pedPool ? *g_pedPool : nullptr;
        if(pool)
        {
            uint8_t* objects = *(uint8_t**)(pool + 0);
            uint8_t* flags   = *(uint8_t**)(pool + 4);
            int size         = *(int*)(pool + 8);
            if(objects && flags && size > 0)
            {
                if(size > 140) size = 140;
                for(int i = 0; i < size; ++i)
                {
                    if(flags[i] & 0x80) continue;
                    uint8_t* p = objects + (size_t)i * 0x7CC;
                    if(p == ped || p == F) continue;
                    if(VehOf(p)) continue;
                    if(!IsAlive(p) || !IsInPlayersGroup(p)) continue;
                    float q[3]; GetPos(p, q);
                    float dx = q[0] - me[0], dy = q[1] - me[1];
                    if(dx * dx + dy * dy > BOARD_RADIUS * BOARD_RADIUS) continue;
                    Ord* o = FindOrd(g_board, GetPedRef(p), true);
                    if(now - o->ms < STATE_TIMEOUT_MS) continue;
                    int s = FreeSeat(g_veh, now);
                    if(s < 0) continue;
                    if(GiveEnterPass(p, g_veh, s)) { o->seat = s; o->ms = now; }
                }
            }
        }
    }

    // Drive-by dos passageiros na policia e em ameacas
    {
        void* members[3]; int mSide[3]; int nM = 0;
        bool haveR = false, haveL = false;
        for(int i = 0; i < 3; ++i)
        {
            void* p = PassengerOf(g_veh, i);
            if(!p || p == self || !IsAlive(p) || !IsInPlayersGroup(p)) continue;
            members[nM] = p; mSide[nM] = (i == 1) ? -1 : 1;
            if(mSide[nM] > 0) haveR = true; else haveL = true;
            ++nM;
        }
        if(nM > 0)
        {
            float me[3]; GetPos(self, me);
            const float* R = nullptr; const float* Fw = nullptr;
            uint8_t* vm = *(uint8_t**)(g_veh + 0x14);
            if(vm) { R = (const float*)(vm + 0x00); Fw = (const float*)(vm + 0x10); }

            void* best = nullptr; float bestD2 = MAX_DIST * MAX_DIST; int bestSide = 0;
            if(w) for(int i = 0; i < 10; ++i)
            {
                uint8_t* c = *(uint8_t**)(w + 0x1F4 + 4 * i);
                if(!c || (uintptr_t)c < 0x10000 || !IsAlive(c)) continue;
                float p[3]; GetPos(c, p);
                float dx = p[0] - me[0], dy = p[1] - me[1], dz = p[2] - me[2];
                float d2 = dx * dx + dy * dy + dz * dz; int sd;
                if(d2 < bestD2 && SideOk(me, p, R, Fw, haveR, haveL, &sd)) { bestD2 = d2; best = c; bestSide = sd; }
            }
            uint8_t* pool = g_pedPool ? *g_pedPool : nullptr;
            if(pool)
            {
                uint8_t* objects = *(uint8_t**)(pool + 0);
                uint8_t* flags   = *(uint8_t**)(pool + 4);
                int size         = *(int*)(pool + 8);
                if(objects && flags && size > 0)
                {
                    if(size > 140) size = 140;
                    for(int i = 0; i < size; ++i)
                    {
                        if(flags[i] & 0x80) continue;
                        uint8_t* p = objects + (size_t)i * 0x7CC;
                        if(p == ped || !IsAlive(p) || IsInPlayersGroup(p)) continue;
                        if(!WantsToKill(p, self)) continue;
                        float q[3]; GetPos(p, q);
                        float dx = q[0] - me[0], dy = q[1] - me[1], dz = q[2] - me[2];
                        float d2 = dx * dx + dy * dy + dz * dz; int sd;
                        if(d2 < bestD2 && SideOk(me, q, R, Fw, haveR, haveL, &sd)) { bestD2 = d2; best = p; bestSide = sd; }
                    }
                }
            }
            if(best)
            {
                for(int k = 0; k < nM; ++k)
                {
                    if(bestSide != 0 && mSide[k] != bestSide) continue;
                    Ord* o = FindOrd(g_dby, GetPedRef(members[k]), true);
                    if(now - o->ms < DRIVEBY_COOLDOWN) continue;
                    void* intel = *(void**)((uint8_t*)members[k] + 0x440);
                    if(!intel) continue;
                    void* t = TaskNew(0x80);
                    if(!t) continue;
                    DriveByCtor(t, best, nullptr, 100.0f, 90, 4, mSide[k] > 0);
                    AddTaskPrimaryMaybeInGroup(intel, t, false);
                    o->ms = now;
                }
            }
        }
    }
}

extern "C" void OnModLoad()
{
    void* h = aml->GetLibHandle("libGTASA.so");
    if(!h) return;

    GetPad                     = (GetPad_t)aml->GetSym(h, "_ZN4CPad6GetPadEi");
    HornJustDown               = (HornJustDown_t)aml->GetSym(h, "_ZN4CPad12HornJustDownEv");
    IsAlive                    = (IsAlive_t)aml->GetSym(h, "_ZNK4CPed7IsAliveEv");
    IsInPlayersGroup           = (IsInPlayersGroup_t)aml->GetSym(h, "_ZN10CPedGroups16IsInPlayersGroupEPK4CPed");
    GetPedRef                  = (GetPedRef_t)aml->GetSym(h, "_ZN6CPools9GetPedRefEP4CPed");
    SetHelpMessage             = (Help_t)aml->GetSym(h, "_ZN4CHud14SetHelpMessageEPKcPtbbbj");
    g_timeMs                   = (uint32_t*)aml->GetSym(h, "_ZN6CTimer22m_snTimeInMillisecondsE");
    g_pedPool                  = (uint8_t**)aml->GetSym(h, "_ZN6CPools11ms_pPedPoolE");
    g_radarTraces              = (uint8_t*)aml->GetSym(h, "_ZN6CRadar13ms_RadarTraceE");
    uint32_t vt                = (uint32_t)aml->GetSym(h, "_ZTV11CAutomobile");
    void* pc                   = (void*)aml->GetSym(h, "_ZN10CPlayerPed14ProcessControlEv");
    if(vt) g_vtAuto = vt + 8;

    GetPedByHandle             = (GetPedH_t)aml->GetSym(h, "_ZN6CPools6GetPedEi");
    FindPlayerWanted           = (FindPlayerWanted_t)aml->GetSym(h, "_Z16FindPlayerWantedi");
    TaskNew                    = (TaskNew_t)aml->GetSym(h, "_ZN5CTasknwEj");
    LeaveCarCtor               = (LeaveCar_t)aml->GetSym(h, "_ZN20CTaskComplexLeaveCarC1EP8CVehicleiibb");
    ShuffleCtor                = (Shuffle_t)aml->GetSym(h, "_ZN24CTaskComplexShuffleSeatsC1EP8CVehicle");
    EnterPassengerCtor         = (EnterPassenger_t)aml->GetSym(h, "_ZN31CTaskComplexEnterCarAsPassengerC1EP8CVehicleib");
    WanderCtor                 = (Wander_t)aml->GetSym(h, "_ZN26CTaskComplexCarDriveWanderC1EP8CVehicleif");
    DriveToPointCtor           = (DriveToPoint_t)aml->GetSym(h, "_ZN24CTaskComplexDriveToPointC1EP8CVehicleRK7CVectorfiifi");
    AddTaskPrimaryMaybeInGroup = (AddTask_t)aml->GetSym(h, "_ZN16CPedIntelligence26AddTaskPrimaryMaybeInGroupEP5CTaskb");
    DriveByCtor                = (DriveBy_t)aml->GetSym(h, "_ZN22CTaskSimpleGangDriveByC1EP7CEntityPK7CVectorfaab");
    FindActiveTaskByType       = (FindActiveTask_t)aml->GetSym(h, "_ZNK12CTaskManager20FindActiveTaskByTypeEi");

    if(!GetPad || !HornJustDown || !IsAlive || !IsInPlayersGroup || !GetPedRef || !SetHelpMessage ||
       !g_timeMs || !g_pedPool || !g_radar
