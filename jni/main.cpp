#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

MYMODCFG(local.dynamicpursuit, DynamicPursuit, 1.0, "User")

#define PED_STRIDE       0x7CC
#define VEH_STRIDE       0xA2C
#define OFF_ENT_MATRIX   0x14
#define OFF_ENT_MODEL    0x22
#define OFF_PED_INTEL    0x440
#define OFF_PED_VEHICLE  0x590
#define OFF_PED_TYPE     0x59C
#define OFF_VEH_DRIVER   0x464
#define OFF_WANTED_LEVEL 0x2C
#define T_COP            6
#define MODEL_VCNMAV     488

typedef void    (*FindPlayerCoors_t)(float*, int);
typedef void*   (*FindPlayerWanted_t)(int);
typedef uint8_t (*IsLOSClear_t)(const float*, const float*, bool, bool, bool, bool, bool, bool, bool);
typedef void    (*SetWanted_t)(void*, int);
typedef uint8_t (*IsAlive_t)(void*);
typedef void    (*Help_t)(const char*, uint16_t*, bool, bool, bool, unsigned);
typedef void*   (*TaskNew_t)(unsigned);
typedef void*   (*GoTo_t)(void*, int, const float*, float, float, bool, bool);
typedef void    (*SetTask_t)(void*, void*, int, bool);
typedef void    (*CarGoToCoors_t)(void*, float*, int, bool);
typedef void    (*FlyHeliFixed_t)(void*, float, float, float, float, bool);
typedef void*   (*GetPad_t)(int);
typedef uint8_t (*GetCarGunFired_t)(void*, bool, bool);
typedef void    (*ProcCtrl_t)(void*);
typedef void    (*SteerHeli_t)(void*);

static void*              hGTASA = nullptr;
static FindPlayerCoors_t  FindPlayerCoors = nullptr;
static FindPlayerWanted_t FindPlayerWanted = nullptr;
static IsLOSClear_t       GetIsLineOfSightClear = nullptr;
static SetWanted_t        SetWantedLevel = nullptr;
static IsAlive_t          IsAlive = nullptr;
static Help_t             SetHelpMessage = nullptr;
static TaskNew_t          TaskNew = nullptr;
static GoTo_t             GoToCtor = nullptr;
static SetTask_t          SetTask = nullptr;
static CarGoToCoors_t     GetCarToGoToCoors = nullptr;
static FlyHeliFixed_t     FlyAIHeliToTargetFixed = nullptr;
static GetPad_t           GetPad = nullptr;
static GetCarGunFired_t   GetCarGunFired = nullptr;

static uint32_t*          g_timeMs  = nullptr;
static uint8_t**          g_pedPool = nullptr;
static uint8_t**          g_vehPool = nullptr;

static ProcCtrl_t         origProcessControl = nullptr;
static SteerHeli_t        origSteerPoliceHeli = nullptr;
static SteerHeli_t        origSteerFlyAway = nullptr;
static SteerHeli_t        origSteerKeepInView = nullptr;

enum PursuitState { PS_IDLE = 0, PS_SPOTTED = 1, PS_SEARCHING = 2 };
static PursuitState g_state = PS_IDLE;
static float        g_lkp[3] = {0, 0, 0};
static void*        g_knownVeh = nullptr;
static uint32_t     g_lastSeenMs = 0;
static uint32_t     g_lastScanMs = 0;
static uint32_t     g_lastOrderMs = 0;
static float        g_heliAngle = 0.0f;

static void GetPos(void* ent, float* out)
{
    uint8_t* e = (uint8_t*)ent;
    uint8_t* m = *(uint8_t**)(e + OFF_ENT_MATRIX);
    const float* p = m ? (const float*)(m + 0x30) : (const float*)(e + 4);
    out[0] = p[0]; out[1] = p[1]; out[2] = p[2];
}

static void ShowMsg(const char* txt)
{
    if (!SetHelpMessage) return;
    uint16_t w[64]; int i = 0;
    for (; txt[i] && i < 63; ++i) w[i] = (uint16_t)(uint8_t)txt[i];
    w[i] = 0;
    SetHelpMessage("DYNPUR", w, true, false, false, 3000);
}

static bool HasLineOfSightToPlayer(const float* playerPos, void* playerVeh)
{
    uint8_t* pp = g_pedPool ? *g_pedPool : nullptr;
    if (!pp) return false;
    uint8_t* objs = *(uint8_t**)(pp + 0), *flags = *(uint8_t**)(pp + 4);
    int sz = *(int*)(pp + 8);
    if (!objs || !flags || sz <= 0) return false;
    if (sz > 140) sz = 140;

    float eyeP[3] = { playerPos[0], playerPos[1], playerPos[2] + 0.6f };
    for (int i = 0; i < sz; ++i)
    {
        if (flags[i] & 0x80) continue;
        uint8_t* p = objs + (size_t)i * PED_STRIDE;
        if (*(int*)(p + OFF_PED_TYPE) != T_COP || !IsAlive(p)) continue;

        float cp[3]; GetPos(p, cp);
        float dx = cp[0] - playerPos[0], dy = cp[1] - playerPos[1], dz = cp[2] - playerPos[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        float maxRange = (playerVeh && playerVeh != g_knownVeh) ? 18.0f : 48.0f;
        if (d2 > maxRange * maxRange) continue;

        float eyeC[3] = { cp[0], cp[1], cp[2] + 0.65f };
        if (GetIsLineOfSightClear(eyeC, eyeP, true, true, false, true, false, false, false))
            return true;
    }
    return false;
}

static void OrderSearchUnits(uint32_t now)
{
    if (now - g_lastOrderMs < 3500) return;
    g_lastOrderMs = now;

    // 1. Viaturas: usa CCarAI::GetCarToGoToCoors no VEICULO (nao trava motorista dentro do carro/moto!)
    if (uint8_t* vp = g_vehPool ? *g_vehPool : nullptr; vp && GetCarToGoToCoors)
    {
        uint8_t* objs = *(uint8_t**)(vp + 0), *flags = *(uint8_t**)(vp + 4);
        int sz = *(int*)(vp + 8); if (sz > 110) sz = 110;
        for (int i = 0, sent = 0; i < sz && sent < 4; ++i)
        {
            if (flags[i] & 0x80) continue;
            uint8_t* v = objs + (size_t)i * VEH_STRIDE;
            void* drv = *(void**)(v + OFF_VEH_DRIVER);
            if (!drv || *(int*)((uint8_t*)drv + OFF_PED_TYPE) != T_COP || !IsAlive(drv)) continue;
            float vpPos[3]; GetPos(v, vpPos);
            float dx = vpPos[0] - g_lkp[0], dy = vpPos[1] - g_lkp[1];
            float d2 = dx * dx + dy * dy;
            // Se ja chegou perto do LKP (< 14m), nao manda dirigir em cima: deixa o policial sair normalmente!
            if (d2 < 14.0f * 14.0f || d2 > 110.0f * 110.0f) continue;

            float pt[3] = { g_lkp[0] + (sent - 1.5f) * 8.0f, g_lkp[1] + ((sent & 1) ? 8.0f : -8.0f), g_lkp[2] };
            GetCarToGoToCoors(v, pt, 0, false);
            ++sent;
        }
    }

    // 2. Policiais a pe: apenas se estiverem longe (> 10m), preservando a capacidade de prender de perto
    if (uint8_t* pp = g_pedPool ? *g_pedPool : nullptr; pp && TaskNew && GoToCtor && SetTask)
    {
        uint8_t* objs = *(uint8_t**)(pp + 0), *flags = *(uint8_t**)(pp + 4);
        int sz = *(int*)(pp + 8); if (sz > 140) sz = 140;
        for (int i = 0, sent = 0; i < sz && sent < 4; ++i)
        {
            if (flags[i] & 0x80) continue;
            uint8_t* p = objs + (size_t)i * PED_STRIDE;
            if (*(int*)(p + OFF_PED_TYPE) != T_COP || *(void**)(p + OFF_PED_VEHICLE) || !IsAlive(p)) continue;
            float cp[3]; GetPos(p, cp);
            float dx = cp[0] - g_lkp[0], dy = cp[1] - g_lkp[1];
            float d2 = dx * dx + dy * dy;
            if (d2 < 10.0f * 10.0f || d2 > 85.0f * 85.0f) continue;

            void* intel = *(void**)(p + OFF_PED_INTEL);
            void* task = intel ? TaskNew(0x80) : nullptr;
            if (!task) continue;
            GoToCtor(task, 5, g_lkp, 3.0f, 3.0f, false, false);
            SetTask(intel, task, 3, false); // Slot secundario e force=false: nunca cancela prisao!
            ++sent;
        }
    }
}

static bool HandleHeliOrbit(void* heli)
{
    // Impede helicóptero da polícia E helicóptero de notícias (488) de rastrearem CJ escondido
    if (g_state != PS_SEARCHING || !FlyAIHeliToTargetFixed) return false;
    g_heliAngle += 0.04f;
    if (g_heliAngle > 6.283f) g_heliAngle -= 6.283f;
    bool isNews = (*(uint16_t*)((uint8_t*)heli + OFF_ENT_MODEL) == MODEL_VCNMAV);
    float rad = isNews ? 65.0f : 50.0f;
    float alt = isNews ? 42.0f : 32.0f;
    FlyAIHeliToTargetFixed(heli, g_heliAngle + 1.57f,
        g_lkp[0] + cosf(g_heliAngle) * rad,
        g_lkp[1] + sinf(g_heliAngle) * rad,
        g_lkp[2] + alt, false);
    return true;
}

static void HookOf_SteerHeliAsPolice(void* h) { if (!HandleHeliOrbit(h) && origSteerPoliceHeli) origSteerPoliceHeli(h); }
static void HookOf_SteerHeliFlyAway(void* h)  { if (!HandleHeliOrbit(h) && origSteerFlyAway)    origSteerFlyAway(h); }
static void HookOf_SteerHeliKeepInView(void* h) { if (!HandleHeliOrbit(h) && origSteerKeepInView) origSteerKeepInView(h); }

static void HookOf_PlayerPed_ProcessControl(void* self)
{
    if (origProcessControl) origProcessControl(self);

    uint32_t now = g_timeMs ? *g_timeMs : 0;
    void* wanted = FindPlayerWanted(-1);
    int level = wanted ? *(int*)((uint8_t*)wanted + OFF_WANTED_LEVEL) : 0;
    if (level <= 0)
    {
        g_state = PS_IDLE;
        g_knownVeh = nullptr;
        return;
    }

    if (now - g_lastScanMs < 350) return;
    g_lastScanMs = now;

    float pos[3] = {0, 0, 0};
    FindPlayerCoors(pos, -1);
    void* curVeh = *(void**)((uint8_t*)self + OFF_PED_VEHICLE);

    // Detecta tiros de dentro do veiculo para revelar veiculo novo
    if (curVeh && curVeh != g_knownVeh && GetPad && GetCarGunFired)
    {
        if (void* pad = GetPad(0); pad && GetCarGunFired(pad, false, false))
        {
            g_knownVeh = curVeh;
            ShowMsg("Tiros! Policia identificou seu veiculo!");
        }
    }

    if (HasLineOfSightToPlayer(pos, curVeh))
    {
        memcpy(g_lkp, pos, sizeof(pos));
        g_knownVeh = curVeh;
        g_lastSeenMs = now;
        if (g_state != PS_SPOTTED)
        {
            g_state = PS_SPOTTED;
            ShowMsg("Policia avistou voce!");
        }
        return;
    }

    if (g_state == PS_IDLE)
    {
        memcpy(g_lkp, pos, sizeof(pos));
        g_lastSeenMs = now;
        g_state = PS_SPOTTED;
        return;
    }

    if (g_state == PS_SPOTTED && now - g_lastSeenMs >= 2500)
    {
        g_state = PS_SEARCHING;
        if (curVeh && curVeh != g_knownVeh)
            ShowMsg("Veiculo desconhecido! Policia nao te reconhece.");
        else
            ShowMsg("Fora de vista! Policia procurando na area...");
    }

    if (g_state == PS_SEARCHING)
    {
        OrderSearchUnits(now);
        if (now - g_lastSeenMs >= 25000)
        {
            ShowMsg("Voce despistou a policia!");
            SetWantedLevel(wanted, 0);
            g_state = PS_IDLE;
        }
    }
}

extern "C" void OnModLoad()
{
    hGTASA = (void*)aml->GetLib("libGTASA.so");
    if (!hGTASA) return;

    FindPlayerCoors        = (FindPlayerCoors_t) aml->GetSym(hGTASA, "_Z15FindPlayerCoorsi");
    FindPlayerWanted       = (FindPlayerWanted_t)aml->GetSym(hGTASA, "_Z16FindPlayerWantedi");
    GetIsLineOfSightClear  = (IsLOSClear_t)      aml->GetSym(hGTASA, "_ZN6CWorld21GetIsLineOfSightClearERK7CVectorS2_bbbbbbb");
    SetWantedLevel         = (SetWanted_t)       aml->GetSym(hGTASA, "_ZN7CWanted14SetWantedLevelEi");
    IsAlive                = (IsAlive_t)         aml->GetSym(hGTASA, "_ZNK4CPed7IsAliveEv");
    SetHelpMessage         = (Help_t)            aml->GetSym(hGTASA, "_ZN4CHud14SetHelpMessageEPKcPtbbbj");
    TaskNew                = (TaskNew_t)         aml->GetSym(hGTASA, "_ZN5CTasknwEj");
    GoToCtor               = (GoTo_t)            aml->GetSym(hGTASA, "_ZN34CTaskComplexGoToPointAndStandStillC1EiRK7CVectorffbb");
    SetTask                = (SetTask_t)         aml->GetSym(hGTASA, "_ZN12CTaskManager7SetTaskEP5CTaskib");
    GetCarToGoToCoors      = (CarGoToCoors_t)    aml->GetSym(hGTASA, "_ZN6CCarAI17GetCarToGoToCoorsEP8CVehicleP7CVectorib");
    FlyAIHeliToTargetFixed = (FlyHeliFixed_t)    aml->GetSym(hGTASA, "_ZN8CCarCtrl34FlyAIHeliToTarget_FixedOrientationEP5CHelif7CVectorb");
    GetPad                 = (GetPad_t)          aml->GetSym(hGTASA, "_ZN4CPad6GetPadEi");
    GetCarGunFired         = (GetCarGunFired_t)  aml->GetSym(hGTASA, "_ZN4CPad14GetCarGunFiredEbb");

    g_timeMs  = (uint32_t*)aml->GetSym(hGTASA, "_ZN6CTimer22m_snTimeInMillisecondsE");
    g_pedPool = (uint8_t**)aml->GetSym(hGTASA, "_ZN6CPools11ms_pPedPoolE");
    g_vehPool = (uint8_t**)aml->GetSym(hGTASA, "_ZN6CPools15ms_pVehiclePoolE");

    auto hk = [](const char* s, void* f, void** o) {
        if (uintptr_t a = aml->GetSym(hGTASA, s)) aml->Hook((void*)a, f, o);
    };
    hk("_ZN10CPlayerPed14ProcessControlEv", (void*)HookOf_PlayerPed_ProcessControl, (void**)&origProcessControl);
    hk("_ZN8CCarCtrl23SteerAIHeliAsPoliceHeliEP11CAutomobile", (void*)HookOf_SteerHeliAsPolice, (void**)&origSteerPoliceHeli);
    hk("_ZN8CCarCtrl31SteerAIHeliFlyingAwayFromPlayerEP11CAutomobile", (void*)HookOf_SteerHeliFlyAway, (void**)&origSteerFlyAway);
    hk("_ZN8CCarCtrl29SteerAIHeliToKeepEntityInViewEP11CAutomobile", (void*)HookOf_SteerHeliKeepInView, (void**)&origSteerKeepInView);
}
