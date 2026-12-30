#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <android/log.h>
#include <cstdint>
#include <cstdio>

#define LOG_TAG "SpawnedCJVoice"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

MYMODCFG(local.spawnedcjvoice, SpawnedCJVoice, 1.0, Gemini)
NEEDGAME(com.rockstargames.gtasa)

// Offset verificado na libStyleKeeper.so (GTA SA Mobile v2.00 armeabi-v7a)
static constexpr uintptr_t kPedModelIndexOffset = 0x26;

static void* hGTASA = nullptr;

// Símbolos verificados na libGTASA.so v2.00
using FindPlayerPed_t    = void* (*)(int playerId);
using CPedEnableSpeech_t = void  (*)(void* ped);
using AEEnableSpeech_t   = void  (*)(void* ae);
using AEInit_t           = void  (*)(void* ae, void* entity);
using CPedSay_t          = void  (*)(void* ped, uint16_t phrase, uint32_t startTimeDelay, float probability, uint8_t overrideSilence, uint8_t isForceAudible, uint8_t isFrontEnd);
using AEAddSayEvent_t    = void  (*)(void* ae, int audioEvent, int16_t phrase, uint32_t startTimeDelay, float probability, uint8_t overrideSilence, uint8_t isForceAudible, uint8_t isFrontEnd);

static FindPlayerPed_t    fnFindPlayerPed    = nullptr;
static CPedEnableSpeech_t fnCPedEnableSpeech = nullptr;
static AEEnableSpeech_t   fnAEEnableSpeech   = nullptr;

static AEInit_t        origAEInit        = nullptr;
static CPedSay_t       origCPedSay       = nullptr;
static AEAddSayEvent_t origAEAddSayEvent = nullptr;

static bool g_LogPlayerSpeech         = true;
static bool g_ForceAudibleOnSpawnedCJ = true;

static inline bool IsPlayerCJ(void* ped)
{
    if (!ped || !fnFindPlayerPed) return false;
    return ped == fnFindPlayerPed(-1);
}

static inline bool IsSpawnedCJ(void* ped)
{
    if (!ped || !fnFindPlayerPed) return false;
    if (ped == fnFindPlayerPed(-1)) return false;
    uint16_t modelId = *reinterpret_cast<uint16_t*>(reinterpret_cast<uintptr_t>(ped) + kPedModelIndexOffset);
    return modelId == 0;
}

static void AppendSpeechLog(const char* source, int phrase, int audioEvent)
{
    static const char* kLogPath =
        "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/cj_speech_log.txt";
    FILE* fp = std::fopen(kLogPath, "a");
    if (fp) {
        std::fprintf(fp, "[%s] phrase=%d audioEvent=%d\n", source, phrase, audioEvent);
        std::fclose(fp);
    }
    LOGI("[%s] phrase=%d audioEvent=%d", source, phrase, audioEvent);
}

static void Hook_AEInit(void* self, void* entity)
{
    if (origAEInit) {
        origAEInit(self, entity);
    }
    if (IsSpawnedCJ(entity)) {
        if (fnAEEnableSpeech) fnAEEnableSpeech(self);
        if (fnCPedEnableSpeech) fnCPedEnableSpeech(entity);
        LOGI("Fala reativada para CJ spawnado: %p", entity);
    }
}

static void Hook_CPedSay(void* ped, uint16_t phrase, uint32_t startTimeDelay,
                         float probability, uint8_t overrideSilence,
                         uint8_t isForceAudible, uint8_t isFrontEnd)
{
    if (g_LogPlayerSpeech && IsPlayerCJ(ped)) {
        AppendSpeechLog("CPed::Say", static_cast<int>(phrase), -1);
    }

    if (IsSpawnedCJ(ped)) {
        if (fnCPedEnableSpeech) fnCPedEnableSpeech(ped);
        if (g_ForceAudibleOnSpawnedCJ) {
            overrideSilence = 1;
            isForceAudible  = 1;
            probability     = 1.0f;
        }
    }

    if (origCPedSay) {
        origCPedSay(ped, phrase, startTimeDelay, probability,
                    overrideSilence, isForceAudible, isFrontEnd);
    }
}

static void Hook_AEAddSayEvent(void* self, int audioEvent, int16_t phrase,
                               uint32_t startTimeDelay, float probability,
                               uint8_t overrideSilence, uint8_t isForceAudible,
                               uint8_t isFrontEnd)
{
    if (g_LogPlayerSpeech && phrase >= 0) {
        AppendSpeechLog("AE::AddSayEvent", static_cast<int>(phrase), audioEvent);
    }
    if (origAEAddSayEvent) {
        origAEAddSayEvent(self, audioEvent, phrase, startTimeDelay, probability,
                          overrideSilence, isForceAudible, isFrontEnd);
    }
}

extern "C" void OnModLoad()
{
    logger->SetTag(LOG_TAG);

    g_LogPlayerSpeech         = cfg->GetBool("LogPlayerSpeech", true, "Logging");
    g_ForceAudibleOnSpawnedCJ = cfg->GetBool("ForceAudible", true, "Voice");
    cfg->Save();

    hGTASA = aml->GetLibHandle("libGTASA.so");
    if (!hGTASA) {
        LOGI("libGTASA.so nao encontrada!");
        return;
    }

    fnFindPlayerPed    = reinterpret_cast<FindPlayerPed_t>(aml->GetSym(hGTASA, "_Z13FindPlayerPedi"));
    fnCPedEnableSpeech = reinterpret_cast<CPedEnableSpeech_t>(aml->GetSym(hGTASA, "_ZN4CPed15EnablePedSpeechEv"));
    fnAEEnableSpeech   = reinterpret_cast<AEEnableSpeech_t>(aml->GetSym(hGTASA, "_ZN23CAEPedSpeechAudioEntity15EnablePedSpeechEv"));

    void* symAEInit   = reinterpret_cast<void*>(aml->GetSym(hGTASA, "_ZN23CAEPedSpeechAudioEntity10InitialiseEP7CEntity"));
    void* symCPedSay  = reinterpret_cast<void*>(aml->GetSym(hGTASA, "_ZN4CPed3SayEtjfhhh"));
    void* symAEAddSay = reinterpret_cast<void*>(aml->GetSym(hGTASA, "_ZN23CAEPedSpeechAudioEntity11AddSayEventEisjfhhh"));

    if (symAEInit) {
        aml->Hook(symAEInit, reinterpret_cast<void*>(Hook_AEInit), reinterpret_cast<void**>(&origAEInit));
    }
    if (symCPedSay) {
        aml->Hook(symCPedSay, reinterpret_cast<void*>(Hook_CPedSay), reinterpret_cast<void**>(&origCPedSay));
    }
    if (symAEAddSay) {
        aml->Hook(symAEAddSay, reinterpret_cast<void*>(Hook_AEAddSayEvent), reinterpret_cast<void**>(&origAEAddSayEvent));
    }

    LOGI("SpawnedCJVoice carregado com sucesso.");
}
