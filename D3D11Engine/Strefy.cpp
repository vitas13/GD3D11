#include "Strefy.h"
#include "ScriptSteps.h"

#include <algorithm>
#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <vector>

#include "Detours/detours.h"

namespace Strefy {
    std::atomic<bool> On{ false };
    constinit thread_local Thread* Tls = nullptr;
    std::atomic<unsigned> ScriptSampleAsked{ 0 };

    namespace {
        std::mutex g_Lock;
        Thread* g_Threads = nullptr;
        unsigned long g_MainThread = 0;
        unsigned g_Frames = 0;
        unsigned long long g_LastFrame = 0;
        unsigned long long g_FrameTicks = 0;
        unsigned long long g_CalibrationTicks = 0;
        long long g_CalibrationQpc = 0;

        enum class Label { None, This, ThisNpc, ArgText, Script, Message };

        struct Probe {
            unsigned Address;
            const char* Name;
            Label Text = Label::None;
            void* Original = nullptr;
        };

        struct Event {
            const char* Name;
            char Text[96];
            unsigned long long Ticks;
            bool Always;
        };

        struct Pending {
            void* Return;
            unsigned long long Start;
            const Probe* Source;
            bool Counted;
            char Text[96];
        };

        constexpr int kSampleDepth = 16;

        struct Sample {
            unsigned long long At;
            int External;
            int Depth;
            int Positions[kSampleDepth];
        };

        constexpr double kReportedMs = 0.25;
        constexpr size_t kMaxSamples = 60000;
        std::vector<Sample> g_Samples;
        size_t g_FrameSamples = 0;
        bool g_KeepSamples = false;
        std::atomic<bool> g_Sampling{ false };
        std::map<std::string, unsigned> g_Messages;
        double g_SlowMs = 0.0;
        std::string g_SlowPath;
        std::vector<Event> g_Events;

        constexpr int kMaxPending = 512;
        Pending g_Pending[kMaxPending];
        int g_Depth = 0;

        Probe g_Probes[] = {
            { 0x621700, "S zCWorld::Render" },
            { 0x626050, "S zCWorld::MoveVobs" },
            { 0x6260E0, "S zCWorld::AdvanceClock" },
            { 0x5F98A0, "S zCTimer::FrameUpdate" },
            { 0x777BE0, "S oCSpawnManager::CheckInsertNpcs" },
            { 0x4898B0, "S oCVisualFX::SetupAIForAllFXInWorld" },
            { 0x780D80, "S oCWorldTimer::Timer" },
            { 0x5DD4F0, "S zCResourceManager::DoFrameActivity" },
            { 0x602C60, "S zCVob::DoFrameActivity" },
            { 0x785F70, "S zCEventManager::DoFrameActivity" },
            { 0x6C3140, "S oCGame::UpdatePlayerStatus" },
            { 0x69BAB0, "S oCAIHuman::DoAI" },
            { 0x69F8C0, "S oCAIVobMove::DoAI" },
            { 0x4A4FB0, "S zCAICamera::DoAI" },
            { 0x73E480, "S oCNpc::ProcessNpc" },
            { 0x76D1A0, "S oCNpc_States::DoAIState" },
            { 0x7929D0, "S zCParser::CallFunc(int)" },
            { 0x7929F0, "S zCParser::CallFunc(name)", Label::Script },
            { 0x57CA90, "S zCModel::AdvanceAnis" },
            { 0x742A20, "S oCNpc::DoDoAniEvents" },
            { 0x75DD30, "S oCNpc::PerceptionCheck" },
            { 0x75DBE0, "S oCNpc::PerceiveAll" },
            { 0x61DA80, "S zCVob::BeginMovement" },
            { 0x61E0D0, "S zCVob::EndMovement" },
            { 0x61EDC0, "S zCVob::CollectCollisionContext" },
            { 0x61F060, "S zCVob::CheckAndResolveCollisions" },
            { 0x4F3D60, "S zCSndSys_MSS::DoSoundUpdate" },
            { 0x5AF160, "S zCParticleFX::UpdateParticleFX" },
            { 0x5053E0, "S sysEvent" },
            { 0x4B5D30, "S zCMovementTracker::UpdatePlayerPos" },
            { 0x6900E0, "S zCViewDraw::Render" },
            { 0x7A63C0, "S zCView::Blit" },
            { 0x6CA910, "S oCGame::RenderBlit" },
            { 0x4D5700, "S zCInput_Win32::ProcessInputEvents" },
            { 0x6207F0, "S zCWorld::ProcessZones" },
            { 0x621960, "S zCWorld::TraceRayFirstHit(a)" },
            { 0x621B80, "S zCWorld::TraceRayNearestHit(a)" },
            { 0x621E70, "S zCWorld::TraceRayFirstHit(b)" },
            { 0x621FA0, "S zCWorld::TraceRayNearestHit(b)" },
            { 0x5E8C20, "S zCSkyControler_Outdoor::Interpolate" },
            { 0x5EB3D0, "S zCSkyControler_Outdoor::RenderSky" },
            { 0x5EB580, "S zCSkyControler_Outdoor::RenderSkyPost" },
            { 0x530080, "S zCBspTree::Render" },
            { 0x6CABB0, "S oCGame::CheckObjectRoutines" },
            { 0x660BB0, "S oCInformationManager::Update" },
            { 0x75F360, "S oCNpc::ProcessAITimer" },
            { 0x704B90, "S oCItemContainer::Container_Draw" },
            { 0x4816C0, "S oCarsten_PerFrame" },
            { 0x64DF20, "S zCRnd_D3D::EndFrame" },
            { 0x657670, "S zCRnd_D3D::Vid_Blit" },
            { 0x50E440, "S zCAIPlayer::CalcStateVars" },
            { 0x50DC40, "S zCAIPlayer::CheckPhysics" },
            { 0x579170, "S zCModel::CalcModelBBox3DWorld" },
            { 0x7780B0, "S oCSpawnManager::CheckInsertNpc" },
            { 0x7792E0, "S oCSpawnManager::CheckRemoveNpc" },
            { 0x745D40, "S oCNpc::Enable", Label::ThisNpc },
            { 0x745A20, "S oCNpc::Disable", Label::ThisNpc },
            { 0x738480, "S oCNpc::InitModel", Label::ThisNpc },
            { 0x738350, "S oCNpc::SetAdditionalVisuals", Label::ThisNpc },
            { 0x5F54D0, "S zCTexture::LoadResourceData", Label::This },
            { 0x5F4360, "S zCTexture::LoadSingle", Label::ArgText },
            { 0x589250, "S zCModelPrototype::Load", Label::ArgText },
            { 0x5A01D0, "S zCModelMeshLib::LoadMDM(a)" },
            { 0x5A07A0, "S zCModelMeshLib::LoadMDM(b)" },
            { 0x5A3900, "S zCMorphMeshProto::Load", Label::ArgText },
            { 0x5C7180, "S zCProgMeshProto::Load(a)", Label::ArgText },
            { 0x5CD270, "S zCProgMeshProto::Load(b)", Label::This },
            { 0x4ED960, "S zCSndSys_MSS::LoadSoundFX", Label::ArgText },
            { 0x4EE120, "S zCSndSys_MSS::LoadSoundFXScript", Label::ArgText },
            { 0x5DD040, "S zCResourceManager::CacheIn" },
            { 0x5DCF60, "S zCResourceManager::LoadResource" },
            { 0x5DCA30, "S zCResourceManager::PurgeCaches" },
            { 0x448D30, "S zFILE_VDFS::Open(a)" },
            { 0x449120, "S zFILE_VDFS::Open(b)" },
            { 0x53AB90, "S zCRayTurboAdmin::GetOrCreate" },
            { 0x52BCD0, "S zCBspTree::DisposeTree" },
            { 0x44C8D0, "S zERROR::Report", Label::Message },
        };

        long long Qpc() {
            LARGE_INTEGER value;
            QueryPerformanceCounter( &value );
            return value.QuadPart;
        }

        double TicksPerMs() {
            LARGE_INTEGER frequency;
            QueryPerformanceFrequency( &frequency );
            const double seconds = static_cast<double>( Qpc() - g_CalibrationQpc ) / static_cast<double>( frequency.QuadPart );
            return seconds > 0.0 ? static_cast<double>( __rdtsc() - g_CalibrationTicks ) / seconds / 1000.0 : 1.0;
        }

        void Clear( Node& node ) {
            node.Ticks = node.SeenTicks = 0;
            node.Calls = node.SeenCalls = 0;
            for ( Node* child = node.Child; child; child = child->Next ) Clear( *child );
        }

        void Print( FILE* file, const Node& node, int depth, double scale, double callScale, double threshold ) {
            std::vector<const Node*> children;
            double inside = 0.0;
            for ( const Node* child = node.Child; child; child = child->Next ) {
                children.push_back( child );
                inside += child->Ticks * scale;
            }
            std::sort( children.begin(), children.end(), []( const Node* a, const Node* b ) { return a->Ticks > b->Ticks; } );
            const double own = node.Ticks * scale;
            if ( node.Parent && own >= threshold )
                fprintf( file, "%d\t%.4f\t%.4f\t%.2f\t%s\n", depth, own, own - inside, node.Calls * callScale, node.Name );
            for ( const Node* child : children )
                if ( child->Ticks * scale >= threshold ) Print( file, *child, depth + 1, scale, callScale, threshold );
        }

        unsigned long long Settle( Node& node, int depth, double perMs, std::string* report ) {
            const unsigned long long ticks = node.Ticks - node.SeenTicks;
            const unsigned calls = node.Calls - node.SeenCalls;
            node.SeenTicks = node.Ticks;
            node.SeenCalls = node.Calls;
            unsigned long long inside = 0;
            std::string below;
            for ( Node* child = node.Child; child; child = child->Next )
                inside += Settle( *child, depth + 1, perMs, report ? &below : nullptr );
            if ( report ) {
                if ( node.Parent && ticks / perMs >= kReportedMs )
                    *report += std::format( "Z\t{}\t{:.2f}\t{:.2f}\t{}\t{}\n", depth, ticks / perMs,
                        ( ticks - std::min( ticks, inside ) ) / perMs, calls, node.Name );
                *report += below;
            }
            return ticks;
        }

        std::string TextOf( const Sample& sample ) {
            std::string text = std::to_string( sample.External );
            for ( int i = 0; i < sample.Depth; ++i ) text += "\t" + std::to_string( sample.Positions[i] );
            return text;
        }

        DWORD WINAPI AskForSamples( void* ) {
            for ( ;; ) {
                if ( !g_Sampling.load() || !On.load() ) {
                    Sleep( 20 );
                    continue;
                }
                Sleep( 1 );
                ScriptSampleAsked.store( static_cast<unsigned>( __rdtsc() ) | 1 );
            }
        }

        void SampleScripts( bool on ) {
            static bool started = false;
            g_Samples.reserve( kMaxSamples );
            if ( !started ) CloseHandle( CreateThread( nullptr, 1 << 20, AskForSamples, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr ) );
            started = true;
            g_Sampling.store( on );
        }

        std::string DumpSamples( const std::string& path ) {
            FILE* file = fopen( path.c_str(), "wb" );
            if ( !file ) return "ERR cannot write " + path;
            const size_t count = g_Samples.size();
            fprintf( file, "I\t%u\t%.3f\n", g_Frames, g_FrameTicks / TicksPerMs() );
            for ( const Sample& sample : g_Samples ) fprintf( file, "P\t%s\n", TextOf( sample ).c_str() );
            for ( const auto& [text, times] : g_Messages ) fprintf( file, "M\t%u\t%s\n", times, text.c_str() );
            fclose( file );
            g_Samples.clear();
            g_Messages.clear();
            g_FrameSamples = 0;
            return std::format( "OK {} samples", count );
        }

        void ReportSlowFrame( double ms, double perMs, std::string& report ) {
            const unsigned char* player = *reinterpret_cast<const unsigned char* const*>( 0xAB2684 );
            const auto coordinate = [player]( int offset ) { return player ? *reinterpret_cast<const float*>( player + offset ) : 0.0f; };
            FILE* file = fopen( g_SlowPath.c_str(), "ab" );
            if ( !file ) return;
            fprintf( file, "F\t%.2f\t%u\t%.0f\t%.0f\t%.0f\n%s", ms, g_Frames, coordinate( 0x48 ), coordinate( 0x58 ), coordinate( 0x68 ), report.c_str() );
            for ( const Event& event : g_Events )
                if ( event.Always || event.Ticks / perMs >= kReportedMs ) fprintf( file, "E\t%.2f\t%s\t%s\n", event.Ticks / perMs, event.Name, event.Text );
            for ( size_t i = g_FrameSamples; i < g_Samples.size(); ++i )
                fprintf( file, "P\t%.1f\t%s\n", ( g_Samples[i].At - g_LastFrame ) / perMs, TextOf( g_Samples[i] ).c_str() );
            fclose( file );
        }

        void SettleFrame( unsigned long long frameTicks ) {
            const double perMs = TicksPerMs();
            const double ms = frameTicks / perMs;
            const bool slow = ms >= g_SlowMs;
            std::string report;
            {
                std::lock_guard lock( g_Lock );
                for ( Thread* thread = g_Threads; thread; thread = thread->Next ) {
                    if ( slow ) report += thread->Id == g_MainThread ? "T\tmain\n" : "T\tworker\n";
                    Settle( thread->Root, 0, perMs, slow ? &report : nullptr );
                }
            }
            if ( slow ) ReportSlowFrame( ms, perMs, report );
            g_Events.clear();
            if ( !g_KeepSamples ) g_Samples.clear();
            g_FrameSamples = g_Samples.size();
        }

        std::string Dump( const std::string& path, double threshold ) {
            if ( !g_Frames ) return "ERR no frames";
            FILE* file = fopen( path.c_str(), "wb" );
            if ( !file ) return "ERR cannot write " + path;
            const double scale = 1.0 / TicksPerMs() / g_Frames;
            fprintf( file, "frames\t%u\tms\t%.4f\tticks_per_ms\t%.1f\n", g_Frames, g_FrameTicks * scale, TicksPerMs() );
            std::lock_guard lock( g_Lock );
            for ( const Thread* thread = g_Threads; thread; thread = thread->Next ) {
                fprintf( file, "thread\t%lu\t%s\n", thread->Id, thread->Id == g_MainThread ? "main" : "worker" );
                Print( file, thread->Root, 0, scale, 1.0 / g_Frames, threshold );
            }
            fclose( file );
            return "OK frames=" + std::to_string( g_Frames );
        }

        void ExitStub();

        const char* TextOf( const void* string ) {
            const auto* slot = reinterpret_cast<const char* const*>( static_cast<const unsigned char*>( string ) + 8 );
            if ( !string || IsBadReadPtr( slot, sizeof( *slot ) ) ) return nullptr;
            return IsBadReadPtr( *slot, 1 ) ? nullptr : *slot;
        }

        const char* LabelText( const Probe& probe, void* const* returnSlot ) {
            const auto* self = static_cast<const unsigned char*>( returnSlot[-3] );
            switch ( probe.Text ) {
            case Label::This: return self ? TextOf( self + 0x10 ) : nullptr;
            case Label::ThisNpc: return self ? TextOf( self + 0x124 ) : nullptr;
            case Label::ArgText: return TextOf( returnSlot[1] );
            case Label::Message: return TextOf( returnSlot[3] );
            case Label::Script: {
                auto* parser = static_cast<unsigned char*>( returnSlot[1] );
                if ( !parser ) return nullptr;
                using GetSymbol = void* ( __thiscall* )( void*, int );
                return TextOf( reinterpret_cast<GetSymbol>( 0x7A3EE0 )( parser + 0x10, reinterpret_cast<int>( returnSlot[2] ) ) );
            }
            default: return nullptr;
            }
        }

        void __cdecl ProbeEnter( Probe* probe, void** returnSlot ) {
            if ( GetCurrentThreadId() != g_MainThread || g_Depth >= kMaxPending ) return;
            Pending& pending = g_Pending[g_Depth++];
            pending.Return = *returnSlot;
            pending.Counted = On.load( std::memory_order_relaxed );
            pending.Source = probe;
            pending.Text[0] = 0;
            if ( pending.Counted && ( g_SlowMs > 0.0 || ( g_KeepSamples && probe->Text == Label::Message ) ) && probe->Text != Label::None ) {
                const char* text = LabelText( *probe, returnSlot );
                strncpy_s( pending.Text, text ? text : "-", _TRUNCATE );
                if ( g_KeepSamples && probe->Text == Label::Message && g_Messages.size() < 3000 ) ++g_Messages[pending.Text];
            }
            *returnSlot = reinterpret_cast<void*>( &ExitStub );
            if ( !pending.Counted ) return;
            Enter( probe, probe->Name );
            pending.Start = __rdtsc();
        }

        void* __cdecl ProbeLeave() {
            const Pending& pending = g_Pending[--g_Depth];
            if ( pending.Counted ) {
                if ( pending.Text[0] && g_Events.size() < 4096 ) {
                    Event& event = g_Events.emplace_back( Event{ pending.Source->Name, {}, __rdtsc() - pending.Start, pending.Source->Text == Label::Message } );
                    memcpy( event.Text, pending.Text, sizeof( event.Text ) );
                }
                Leave( Tls, pending.Start );
            }
            return pending.Return;
        }

        __declspec( naked ) void ExitStub() {
            __asm {
                sub esp, 4
                pushfd
                pushad
                call ProbeLeave
                mov [esp + 36], eax
                popad
                popfd
                ret
            }
        }

        std::string InstallProbes() {
            static bool installed = false;
            if ( installed ) return "OK already installed";
            installed = true;
            constexpr size_t kThunkSize = 32;
            auto* code = static_cast<unsigned char*>( VirtualAlloc( nullptr, std::size( g_Probes ) * kThunkSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE ) );
            if ( !code ) return "ERR no memory for the probes";
            int attached = 0;
            std::string failed;
            for ( Probe& probe : g_Probes ) {
                unsigned char* at = code;
                code += kThunkSize;
                auto put = [&]( std::initializer_list<unsigned char> bytes ) { for ( unsigned char byte : bytes ) *at++ = byte; };
                auto put32 = [&]( unsigned value ) { memcpy( at, &value, 4 ); at += 4; };
                unsigned char* thunk = at;
                put( { 0x9C, 0x60, 0x8D, 0x44, 0x24, 0x24, 0x50, 0x68 } );
                put32( reinterpret_cast<unsigned>( &probe ) );
                put( { 0xE8 } );
                put32( reinterpret_cast<unsigned>( &ProbeEnter ) - reinterpret_cast<unsigned>( at + 4 ) );
                put( { 0x83, 0xC4, 0x08, 0x61, 0x9D, 0xFF, 0x25 } );
                put32( reinterpret_cast<unsigned>( &probe.Original ) );
                probe.Original = reinterpret_cast<void*>( probe.Address );
                DetourTransactionBegin();
                DetourUpdateThread( GetCurrentThread() );
                const LONG error = DetourAttach( &probe.Original, thunk );
                if ( error == NO_ERROR && DetourTransactionCommit() == NO_ERROR ) {
                    ++attached;
                } else {
                    DetourTransactionAbort();
                    failed += std::string( " " ) + probe.Name;
                }
            }
            return "OK " + std::to_string( attached ) + " probes" + ( failed.empty() ? "" : ", failed:" + failed );
        }
    }

    Thread* Register() {
        auto* thread = new Thread;
        thread->Id = GetCurrentThreadId();
        thread->Root.Name = "root";
        thread->Current = &thread->Root;
        std::lock_guard lock( g_Lock );
        thread->Next = g_Threads;
        g_Threads = thread;
        Tls = thread;
        return thread;
    }

    Node* AddChild( Node* parent, const void* key, const char* name ) {
        auto* node = new Node;
        node->Key = key;
        node->Name = name;
        node->Parent = parent;
        node->Next = parent->Child;
        parent->Child = node;
        return node;
    }

    void RenameCurrent( const char* name ) {
        Thread* thread = Tls;
        if ( !thread || !thread->Current->Parent ) return;
        Node* parent = thread->Current->Parent;
        Node* node = parent->Child;
        while ( node && node->Key != name ) node = node->Next;
        thread->Current = node ? node : AddChild( parent, name, name );
    }

    void KeepScriptSample( unsigned long long asked, int external, const int* positions, int depth ) {
        if ( GetCurrentThreadId() != g_MainThread || !g_Sampling.load() || g_Samples.size() >= kMaxSamples ) return;
        Sample& sample = g_Samples.emplace_back( Sample{ asked, external, std::min( depth, kSampleDepth ), {} } );
        std::copy_n( positions, sample.Depth, sample.Positions );
    }

    void Frame() {
        g_MainThread = GetCurrentThreadId();
        const unsigned long long now = __rdtsc();
        if ( On.load( std::memory_order_relaxed ) && g_LastFrame ) {
            g_FrameTicks += now - g_LastFrame;
            ++g_Frames;
            if ( g_SlowMs > 0.0 ) SettleFrame( now - g_LastFrame );
        }
        g_LastFrame = g_SlowMs > 0.0 ? __rdtsc() : now;
    }

    std::string Command( const std::string& arg, const std::string& dir ) {
        if ( arg == "on" || arg == "reset" ) {
            {
                std::lock_guard lock( g_Lock );
                for ( Thread* thread = g_Threads; thread; thread = thread->Next ) Clear( thread->Root );
            }
            g_Frames = 0;
            g_FrameTicks = 0;
            g_CalibrationTicks = __rdtsc();
            g_CalibrationQpc = Qpc();
            On = true;
            return "OK";
        }
        if ( arg == "off" ) {
            On = false;
            return "OK";
        }
        if ( arg == "silnik" ) return InstallProbes();
        if ( arg.starts_with( "wolne" ) ) {
            g_SlowMs = arg.size() > 6 ? atof( arg.c_str() + 6 ) : 0.0;
            g_SlowPath = dir + "strefy_wolne.txt";
            g_Events.reserve( 4096 );
            SampleScripts( g_SlowMs > 0.0 || g_KeepSamples );
            return std::format( "OK slow frames from {:.1f} ms", g_SlowMs );
        }
        if ( arg == "skrypty on" ) {
            g_Samples.clear();
            g_FrameSamples = 0;
            g_KeepSamples = true;
            SampleScripts( true );
            return "OK";
        }
        if ( arg == "skrypty off" ) {
            g_KeepSamples = false;
            SampleScripts( g_SlowMs > 0.0 );
            return DumpSamples( dir + "strefy_skrypty.txt" );
        }
        if ( arg.starts_with( "punkty" ) ) return ScriptSteps::CheckWaypointSearch( arg.size() > 7 ? atoi( arg.c_str() + 7 ) : 100 );
        if ( arg.starts_with( "dump" ) ) {
            const std::string name = arg.size() > 5 ? arg.substr( 5 ) : "strefy.tsv";
            return Dump( dir + name, 0.002 );
        }
        return "ERR usage: strefy on|off|reset|silnik|wolne MS|skrypty on|skrypty off|dump [file]";
    }
}

namespace Proby {
    int V[Count] = { 0, 1, 2, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0, 1, 0, 2, 1, 1, 1, 1, 1, 1, 1 };

    void Load() {
        std::ifstream file( "system\\GD3D11\\watki.txt" );
        for ( std::string line; std::getline( file, line ); ) Command( line );
        Logging::Inf( "Thread switches: {}", Command( "" ) );
    }

    std::string Command( const std::string& arg ) {
        int index = -1, value = 0;
        const int fields = sscanf_s( arg.c_str(), "%d %d", &index, &value );
        if ( fields >= 1 && ( index < 0 || index >= Count ) ) return "ERR index";
        if ( fields == 2 ) V[index] = value;
        std::string out = "OK";
        for ( int i = 0; i < Count; ++i )
            if ( V[i] ) out += " " + std::to_string( i ) + "=" + std::to_string( V[i] );
        return out;
    }
}
