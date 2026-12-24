#include "ScriptSteps.h"
#include "GothicMemoryLocations.h"
#include "Strefy.h"

#if defined( BUILD_GOTHIC_2_6_fix ) && !defined( BUILD_SPACER ) && !defined( BUILD_SPACER_NET )
#include <cstddef>

#include "ScriptSteps.inl"

namespace {
    struct Region {
        DWORD Begin;
        DWORD End;
        uint64_t Hash;
    };

    constexpr Region kInterpreter[] = {
        { 0x007918B0, 0x00791957, 0x3E87B05AD50BDFE5ull },
        { 0x00791960, 0x007928CE, 0x15DF720D23F3B133ull },
        { 0x007A1550, 0x007A166C, 0x7531896591732F1Cull },
        { 0x007A1A40, 0x007A1D30, 0x87BBF20346642571ull },
        { 0x007A2F20, 0x007A2F34, 0x34EF1F47D1403E13ull },
        { 0x007A3EE0, 0x007A3EFB, 0x2CD6344351174D3Eull },
        { 0x007A4B10, 0x007A4B2C, 0xC17FCB2893E5CF2Full },
        { 0x007A4C20, 0x007A4C4C, 0xA4FBC9B43F57848Aull },
        { 0x007A4F80, 0x007A5088, 0x18AC5C0795F33D2Dull },
    };

    constexpr DWORD kNextStep = 0x00791A98;
    constexpr BYTE kNextStepCode[] = { 0x8D, 0x7D, 0x48, 0x8B, 0xCF };

    const int* s_Switch = &Proby::V[26];
    DWORD s_AfterNextStep = kNextStep + sizeof( kNextStepCode );
    bool s_Checked = false;
    bool s_Installed = false;

    void __fastcall RunSimpleSteps( ScriptSteps::Parser* parser ) { ScriptSteps::Run( parser ); }

    __declspec( naked ) void NextStep() {
        __asm {
            mov eax, s_Switch
            cmp dword ptr [eax], 0
            je original
            mov ecx, ebp
            call RunSimpleSteps
        original:
            lea edi, [ebp + 0x48]
            mov ecx, edi
            jmp dword ptr [s_AfterNextStep]
        }
    }

    bool IsUntouched( const Region& region ) {
        uint64_t hash = 0xCBF29CE484222325ull;
        for ( DWORD at = region.Begin; at < region.End; ++at ) {
            const bool ours = s_Installed && at >= kNextStep && at < kNextStep + sizeof( kNextStepCode );
            const BYTE byte = ours ? kNextStepCode[at - kNextStep] : *reinterpret_cast<const BYTE*>( at );
            hash = ( hash ^ byte ) * 0x100000001B3ull;
        }
        return hash == region.Hash;
    }

    void Remove() {
        PatchGuard::Write( kNextStep, kNextStepCode, sizeof( kNextStepCode ), "script interpreter" );
        s_Installed = false;
    }
}

void ScriptSteps::Tick() {
    if ( s_Checked ) return;
    s_Checked = true;
    for ( const Region& region : kInterpreter ) {
        if ( IsUntouched( region ) ) continue;
        Logging::Wrn( "Script steps: something changed the interpreter between {:08X} and {:08X}, left as it is", region.Begin, region.End );
        if ( s_Installed ) Remove();
        return;
    }
    if ( s_Installed ) return;
    PatchJMP( kNextStep, reinterpret_cast<DWORD>( &NextStep ) );
    s_Installed = *reinterpret_cast<const BYTE*>( kNextStep ) == 0xE9;
    Logging::Inf( "Script steps: simple steps run in an own loop {}", s_Installed ? "from now on" : "NOT, the patch was refused" );
}

void ScriptSteps::ForgetWorld() { s_Checked = false; }
#else
void ScriptSteps::Tick() {}
void ScriptSteps::ForgetWorld() {}
#endif
