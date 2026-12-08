#include <mod/amlmod.h>
#include <mod/logger.h>
#include <stdint.h>
#include <stdlib.h>
#include <math.h>

MYMOD(net.johnjuan.rioteffects, RiotEffects, 1.0, JohnJuan)

struct CVector { float x, y, z; };
struct CPool { uint8_t* objects; uint8_t* flags; int size; int firstFree; };

static void* g_lib = nullptr;
static uint8_t* pLARiots = nullptr;
static uint8_t* pRiotIntensity = nullptr;
static CPool** pVehPool = nullptr;
static uint32_t* pTimeMs = nullptr;
static void* pFireMgr = nullptr;

static bool  (*IsAlive)(void*) = nullptr;
static float (*FindGroundZ)(float, float) = nullptr;
static void  (*StartFire)(void*, const CVector&, void*, float, uint8_t, int8_t, int) = nullptr;
static bool  (*AddExplosion)(void*, void*, int, CVector, uint32_t, uint8_t, float, uint8_t) = nullptr;

static uint32_t g_lastFireMs = 0;
static uint32_t g_lastBoomMs = 0;

static inline void* Veh(void* p) { return *(void**)((uint8_t*)p + 0x590); }
static inline CVector Pos(void* e) {
    uint8_t* m = *(uint8_t**)((uint8_t*)e + 0x14);
    if(m) return *(CVector*)(m + 0x30);
    return *(CVector*)((uint8_t*)e + 0x04);
}
static inline float Dist2(const CVector& a, const CVector& b) {
    float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return dx*dx + dy*dy + dz*dz;
}

DECL_HOOK(bool, LaRiotsActiveHook) {
    return true;
}

DECL_HOOKv(PlayerControlHook, void* player) {
    PlayerControlHook(player);
    if(!player || !pTimeMs) return;

    if(pLARiots) *pLARiots = 1;
    if(pRiotIntensity) *pRiotIntensity = 100;

    uint32_t now = *pTimeMs;
    CVector pPos = Pos(player);

    // Fogos extras nas redondezas (casas/estruturas proximas)
    if(pFireMgr && StartFire && FindGroundZ && now - g_lastFireMs >= 7000) {
        g_lastFireMs = now;
        float ang = (float)(rand() % 360) * 0.017453f;
        float dist = 25.0f + (float)(rand() % 45);
        CVector fp = { pPos.x + cosf(ang) * dist, pPos.y + sinf(ang) * dist, 0.0f };
        fp.z = FindGroundZ(fp.x, fp.y) + 0.5f;
        StartFire(pFireMgr, fp, nullptr, 1.8f, 1, 1, 8000);
    }

    // Carros distantes explodindo aleatoriamente (35m - 85m, nunca o do jogador)
    if(pVehPool && *pVehPool && AddExplosion && now - g_lastBoomMs >= 11000) {
        g_lastBoomMs = now;
        void* myCar = Veh(player);
        CPool* vp = *pVehPool;
        for(int tries = 0; tries < 12; ++tries) {
            int idx = rand() % vp->size;
            if(vp->flags[idx] & 0x80) continue;
            void* v = vp->objects + idx * 0xA2C;
            if(v == myCar) continue;
            CVector vpPos = Pos(v);
            float d2 = Dist2(pPos, vpPos);
            if(d2 >= 1225.0f && d2 <= 7225.0f) {
                AddExplosion(nullptr, nullptr, 0, vpPos, 0, 1, 1.0f, 0);
                break;
            }
        }
    }
}

#define SYM(var, name) *(uintptr_t*)(&var) = aml->GetSym(g_lib, name)

extern "C" void OnModLoad() {
    g_lib = aml->GetLibHandle("libGTASA.so");
    if(!g_lib) return;

    SYM(pLARiots, "gbLARiots");
    SYM(pRiotIntensity, "_ZN11CTheScripts13RiotIntensityE");
    SYM(pVehPool, "_ZN6CPools15ms_pVehiclePoolE");
    SYM(pTimeMs, "_ZN6CTimer22m_snTimeInMillisecondsE");
    pFireMgr = (void*)aml->GetSym(g_lib, "gFireManager");

    SYM(IsAlive, "_ZNK4CPed7IsAliveEv");
    SYM(FindGroundZ, "_ZN6CWorld19FindGroundZForCoordEff");
    SYM(StartFire, "_ZN12CFireManager15StartScriptFireERK7CVectorP7CEntityfhai");
    SYM(AddExplosion, "_ZN10CExplosion12AddExplosionEP7CEntityS1_14eExplosionType7CVectorjhfh");

    HOOKSYM(LaRiotsActiveHook, g_lib, "_ZN10CGameLogic17LaRiotsActiveHereEv");
    HOOKSYM(PlayerControlHook, g_lib, "_ZN10CPlayerPed14ProcessControlEv");
}
