#include "ScriptSteps.h"
#include "GothicMemoryLocations.h"
#include "Strefy.h"
#include "zCParser.h"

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
        { 0x00791960, 0x00791963, 0x46DF66193B9F400Aull },
        { 0x00791967, 0x007926FD, 0x8097175621B95037ull },
        { 0x00792701, 0x007928CE, 0x3412649B9E6D1BD6ull },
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

    constexpr DWORD kDoStack = 0x00791960;
    constexpr DWORD kReturnToCaller = 0x00792504;
    constexpr int kFrameSize = 22;
    constexpr int kFrameReturn = 20;
    constexpr int kFrameCallerPosition = 3;
    constexpr unsigned kFreshTicks = 30000;

    constexpr DWORD kGame = 0x00AB0884;
    constexpr size_t kGameWorld = 0x08;
    constexpr size_t kWorldWayNet = 0x90;
    constexpr size_t kWayNetList = 0x30;
    constexpr size_t kWaypointName = 0x5C;
    constexpr DWORD kUpperCase = 0x0082FDB8;
    constexpr DWORD kErrorLogFile = 0x008CDCD0 + 0x2C;
    constexpr DWORD kErrorSpyWindow = 0x008CDCD0 + 0x34;

    constexpr char kWaypointSearch[] = "WLD_GETWAYPOINTBYNAME";
    constexpr int kWaypointSearchSteps = 51;
    constexpr uint64_t kWaypointSearchHash = 0x1C858317AA9C50C0ull;
    constexpr char kStackTrace[] = "MEM_PRINTSTACKTRACE";

    struct Text {
        const void* Table;
        unsigned Allocator;
        const unsigned char* Characters;
        unsigned Length;
        unsigned Reserved;
    };

    struct ListNode {
        const void* Compare;
        const unsigned char* Data;
        const ListNode* Next;
    };

    struct LastLeft {
        const int* Frame;
        int External;
        unsigned Time;
    };

    const int* s_Switch = &Proby::V[26];
    const void* s_SampleAsked = &Strefy::ScriptSampleAsked;
    DWORD s_AfterNextStep = kNextStep + sizeof( kNextStepCode );
    bool s_Checked = false;
    bool s_Installed = false;
    int s_WaypointSearch = -1;
    int s_StackTrace = -1;
    LastLeft s_Left{};

    template <typename T>
    const T& Read( const void* base, size_t offset ) { return *reinterpret_cast<const T*>( static_cast<const unsigned char*>( base ) + offset ); }

    unsigned Now() { return static_cast<unsigned>( __rdtsc() ); }

    void Sample( const ScriptSteps::Parser* parser, const int* frame ) {
        const unsigned asked = Strefy::ScriptSampleAsked.exchange( 0 );
        const unsigned long long now = __rdtsc();
        const unsigned age = static_cast<unsigned>( now ) - asked;
        const bool external = s_Left.External >= 0 && s_Left.Frame == frame && static_cast<int>( asked - s_Left.Time ) >= 0;
        if ( ( !external && age > kFreshTicks ) || static_cast<const void*>( parser ) != zCParser::GetParser() ) return;
        int positions[16], depth = 0;
        positions[depth++] = static_cast<int>( parser->Position - parser->Code );
        for ( ; depth < static_cast<int>( std::size( positions ) ) && frame[kFrameReturn] == kReturnToCaller; frame += kFrameSize )
            positions[depth++] = frame[kFrameCallerPosition];
        Strefy::KeepScriptSample( now - age, external ? s_Left.External : -1, positions, depth );
    }

    void __fastcall RunSimpleSteps( ScriptSteps::Parser* parser, const int* frame ) {
        if ( Strefy::ScriptSampleAsked.load( std::memory_order_relaxed ) ) Sample( parser, frame );
        if ( *s_Switch ) ScriptSteps::Run( parser );
        if ( Strefy::On.load( std::memory_order_relaxed ) )
            s_Left = { frame, *parser->Position == ScriptSteps::CallExternal ? ScriptSteps::Argument( parser->Position ) : -1, Now() };
    }

    __declspec( naked ) void NextStep() {
        __asm {
            mov eax, s_Switch
            cmp dword ptr [eax], 0
            jne run
            mov eax, s_SampleAsked
            cmp dword ptr [eax], 0
            je original
        run:
            mov edx, esp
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

    bool IsSameName( const Text& a, const Text& b ) {
        const auto* upper = reinterpret_cast<const unsigned char*>( kUpperCase );
        if ( a.Length != b.Length ) return false;
        for ( unsigned i = 0; i < a.Length; ++i )
            if ( upper[a.Characters[i]] != upper[b.Characters[i]] ) return false;
        return true;
    }

    const ListNode* FirstWaypoint() {
        const void* game = *reinterpret_cast<const void* const*>( kGame );
        const void* world = game ? Read<const void*>( game, kGameWorld ) : nullptr;
        const void* wayNet = world ? Read<const void*>( world, kWorldWayNet ) : nullptr;
        return wayNet ? Read<const ListNode*>( wayNet, kWayNetList ) : nullptr;
    }

    bool FindWaypoint( ScriptSteps::Parser* parser ) {
        const int count = parser->DataCount;
        if ( count < 2 || count > ScriptSteps::kDataSize || parser->Data[count - 1] != ScriptSteps::kVariable ) return false;
        const ListNode* node = FirstWaypoint();
        if ( !node ) return false;
        const Text& wanted = *reinterpret_cast<const Text*>( parser->Data[count - 2] );
        while ( node && node->Data && !IsSameName( Read<Text>( node->Data, kWaypointName ), wanted ) ) node = node->Next;
        parser->Data[count - 2] = node ? reinterpret_cast<int>( node->Data ) : 0;
        parser->Data[count - 1] = ScriptSteps::kValue;
        return true;
    }

    int SearchByScript( ScriptSteps::Parser* parser, const zSTRING& name ) {
        parser->Data[0] = reinterpret_cast<int>( &name );
        parser->Data[1] = ScriptSteps::kVariable;
        parser->DataCount = 2;
        reinterpret_cast<void( __thiscall* )( ScriptSteps::Parser*, int )>( kDoStack )( parser, s_WaypointSearch );
        return parser->DataCount == 2 && parser->Data[1] == ScriptSteps::kValue ? parser->Data[0] : -1;
    }

    int SearchHere( ScriptSteps::Parser* parser, const zSTRING& name ) {
        parser->Data[0] = reinterpret_cast<int>( &name );
        parser->Data[1] = ScriptSteps::kVariable;
        parser->DataCount = 2;
        return FindWaypoint( parser ) && parser->DataCount == 2 && parser->Data[1] == ScriptSteps::kValue ? parser->Data[0] : -2;
    }

    bool IsTraceUnread() {
        return !*reinterpret_cast<const DWORD*>( kErrorSpyWindow ) && !*reinterpret_cast<const DWORD*>( kErrorLogFile );
    }

    const ScriptSteps::Symbol* FindFunction( const ScriptSteps::Parser* parser, const char* name, unsigned parameters ) {
        const ScriptSteps::Symbol* symbol = ScriptSteps::SymbolAt( parser, zCParser::GetParser()->GetIndex( zSTRING( name ) ) );
        if ( !symbol || ( symbol->Flags >> 12 & 0xF ) != ScriptSteps::Function ) return nullptr;
        if ( symbol->Flags & ScriptSteps::kExternal || ( symbol->Flags & ScriptSteps::kElementMask ) != parameters ) return nullptr;
        return symbol;
    }

    uint64_t HashSteps( const ScriptSteps::Parser* parser, int position, int steps ) {
        uint64_t hash = 0xCBF29CE484222325ull;
        const auto add = [&hash]( const unsigned char* bytes, size_t count ) {
            for ( size_t i = 0; i < count; ++i ) hash = ( hash ^ bytes[i] ) * 0x100000001B3ull;
        };
        for ( const unsigned char* step = parser->Code + position; steps > 0; --steps ) {
            add( step, 1 );
            switch ( *step ) {
            case ScriptSteps::CallExternal:
            case ScriptSteps::PushVariable:
            case ScriptSteps::PushInstance:
            case ScriptSteps::SetInstance:
            case ScriptSteps::PushElement: {
                const ScriptSteps::Symbol* symbol = ScriptSteps::SymbolAt( parser, ScriptSteps::Argument( step ) );
                if ( !symbol ) return 0;
                const Text& name = Read<Text>( symbol->Name, 0 );
                add( name.Characters, name.Length );
                if ( *step == ScriptSteps::PushElement ) add( ++step + 4, 1 );
                step += 5;
                break;
            }
            case ScriptSteps::Call:
            case ScriptSteps::PushInt:
            case ScriptSteps::Jump:
            case ScriptSteps::JumpIfFalse:
                step += 5;
                break;
            default:
                ++step;
            }
        }
        return hash;
    }

    void FindKnownFunctions() {
        s_WaypointSearch = s_StackTrace = -1;
        const auto* parser = reinterpret_cast<const ScriptSteps::Parser*>( zCParser::GetParser() );
        if ( const auto* search = FindFunction( parser, kWaypointSearch, 1 ) )
            if ( HashSteps( parser, search->Content, kWaypointSearchSteps ) == kWaypointSearchHash ) s_WaypointSearch = search->Content;
        if ( const auto* trace = FindFunction( parser, kStackTrace, 0 ) ) s_StackTrace = trace->Content;
        Logging::Inf( "Script functions: waypoints by name {}, error traces {}", s_WaypointSearch >= 0 ? "found by the renderer" : "left to the script",
            s_StackTrace >= 0 ? "skipped while nothing reads them" : "left to the script" );
    }

    void Remove() {
        PatchGuard::Write( kNextStep, kNextStepCode, sizeof( kNextStepCode ), "script interpreter" );
        s_Installed = false;
    }
}

bool ScriptSteps::RunKnownFunction( Parser* parser, int target ) {
    if ( target != s_WaypointSearch && target != s_StackTrace ) return false;
    if ( static_cast<const void*>( parser ) != zCParser::GetParser() ) return false;
    if ( target == s_StackTrace ) return Proby::V[28] && IsTraceUnread();
    return Proby::V[27] && parser->Code[target] == PushVariable && FindWaypoint( parser );
}

void ScriptSteps::Tick() {
    if ( s_Checked ) return;
    s_Checked = true;
    FindKnownFunctions();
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

std::string ScriptSteps::CheckWaypointSearch( int every ) {
    if ( s_WaypointSearch < 0 || !FirstWaypoint() ) return "ERR no waypoint search";
    auto* parser = reinterpret_cast<Parser*>( zCParser::GetParser() );
    const unsigned char* position = parser->Position;
    const int count = parser->DataCount;
    int index = 0, tried = 0, found = 0, wrong = 0;
    unsigned long long script = 0, here = 0;
    std::string example;
    for ( const ListNode* node = FirstWaypoint(); node && node->Data; node = node->Next, ++index ) {
        if ( index % std::max( every, 1 ) ) continue;
        const Text& text = Read<Text>( node->Data, kWaypointName );
        const std::string name( reinterpret_cast<const char*>( text.Characters ), text.Length );
        std::string lower = name;
        for ( char& letter : lower ) letter = static_cast<char>( tolower( static_cast<unsigned char>( letter ) ) );
        for ( const std::string& tryName : { name, lower, name + "X" } ) {
            const zSTRING wanted( tryName.c_str() );
            const unsigned long long t0 = __rdtsc();
            const int byScript = SearchByScript( parser, wanted );
            const unsigned long long t1 = __rdtsc();
            const int byUs = SearchHere( parser, wanted );
            here += __rdtsc() - t1;
            script += t1 - t0;
            ++tried;
            if ( byUs > 0 ) ++found;
            if ( byScript != byUs && ++wrong == 1 ) example = std::format( ", first '{}': script {:08X}, here {:08X}", tryName, byScript, byUs );
        }
    }
    parser->Position = position;
    parser->DataCount = count;
    return std::format( "OK {} waypoints, {} names tried, {} found, {} WRONG{}, script {:.3f} ms, here {:.3f} ms each",
        index, tried, found, wrong, example, script / 1e6 / std::max( tried, 1 ), here / 1e6 / std::max( tried, 1 ) );
}
#else
void ScriptSteps::Tick() {}
void ScriptSteps::ForgetWorld() {}
std::string ScriptSteps::CheckWaypointSearch( int ) { return "ERR not on this build"; }
#endif
