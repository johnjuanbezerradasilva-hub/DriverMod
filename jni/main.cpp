#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <stdint.h>

MYMODCFG(local.stylekeeper, StyleKeeper, 2.0, user)

#define OFF_MODEL      0x26
#define OFF_MOTION     0x4E0
#define OFF_ANIMTYPE   0x3C
#define MAX_MODELS     20000

typedef void (*ReApply_t)(void* ped);

static ReApply_t ReApply;
static void**    g_modelInfoPtrs = nullptr;
static uint32_t  g_vtPedInfo     = 0;

static int  g_model = -1;
static int  g_plain = -1;
static bool g_have  = false;

static bool NpcGroup(int model, int* out)
{
    if(model <= 0 || model >= MAX_MODELS) return false;
    uint8_t* mi = (uint8_t*)g_modelInfoPtrs[model];
    if(!mi) return false;
    if(g_vtPedInfo && *(uint32_t*)mi != g_vtPedInfo) return false;
    *out = *(int*)(mi + OFF_ANIMTYPE);
    return true;
}

DECL_HOOKv(PlayerPed_ProcessAnimGroups, void* self)
{
    uint8_t* ped   = (uint8_t*)self;
    int      model = *(uint16_t*)(ped + OFF_MODEL);
    int*     field = (int*)(ped + OFF_MOTION);
    int      cur   = *field;
    int      npc   = 0;

    if(model == 0 || !NpcGroup(model, &npc))
    {
        g_model = model; g_have = false;
        PlayerPed_ProcessAnimGroups(self);
        return;
    }

    if(model != g_model) { g_model = model; g_have = false; }

    if(g_have && cur == npc) *field = g_plain;

    PlayerPed_ProcessAnimGroups(self);
    int after = *field;

    if(!g_have && after != npc) { g_plain = after; g_have = true; }

    if(g_have && after == g_plain)
    {
        *field = npc;
        if(cur != npc) ReApply(self);
    }
}

extern "C" void OnModLoad()
{
    void* h = aml->GetLibHandle("libGTASA.so");
    if(!h) return;

    ReApply = (ReApply_t)aml->GetSym(h, "_ZN10CPlayerPed16ReApplyMoveAnimsEv");
    g_modelInfoPtrs = (void**)aml->GetSym(h, "_ZN10CModelInfo16ms_modelInfoPtrsE");
    uint32_t vt = (uint32_t)aml->GetSym(h, "_ZTV13CPedModelInfo");
    if(vt) g_vtPedInfo = vt + 8;
    void* pc = (void*)aml->GetSym(h, "_ZN10CPlayerPed17ProcessAnimGroupsEv");
    if(!ReApply || !g_modelInfoPtrs || !pc) return;

    HOOKSYM(PlayerPed_ProcessAnimGroups, h, "_ZN10CPlayerPed17ProcessAnimGroupsEv");
}
