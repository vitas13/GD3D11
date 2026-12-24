#include "Strefy.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <vector>

#include "Detours/detours.h"

namespace Strefy {
    std::atomic<bool> On{ false };
    constinit thread_local Thread* Tls = nullptr;

    namespace {
        std::mutex g_Lock;
        Thread* g_Threads = nullptr;
        unsigned long g_MainThread = 0;
        unsigned g_Frames = 0;
        unsigned long long g_LastFrame = 0;
        unsigned long long g_FrameTicks = 0;
        unsigned long long g_CalibrationTicks = 0;
        long long g_CalibrationQpc = 0;

        struct Probe {
            unsigned Address;
            const char* Name;
            void* Original = nullptr;
        };

        struct Pending {
            void* Return;
            unsigned long long Start;
            bool Counted;
        };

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
            { 0x7929F0, "S zCParser::CallFunc(name)" },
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
            node.Ticks = 0;
            node.Calls = 0;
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

        void __cdecl ProbeEnter( Probe* probe, void** returnSlot ) {
            if ( GetCurrentThreadId() != g_MainThread || g_Depth >= kMaxPending ) return;
            Pending& pending = g_Pending[g_Depth++];
            pending.Return = *returnSlot;
            pending.Counted = On.load( std::memory_order_relaxed );
            *returnSlot = reinterpret_cast<void*>( &ExitStub );
            if ( !pending.Counted ) return;
            Enter( probe, probe->Name );
            pending.Start = __rdtsc();
        }

        void* __cdecl ProbeLeave() {
            const Pending& pending = g_Pending[--g_Depth];
            if ( pending.Counted ) Leave( Tls, pending.Start );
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

    void Frame() {
        g_MainThread = GetCurrentThreadId();
        const unsigned long long now = __rdtsc();
        if ( On.load( std::memory_order_relaxed ) && g_LastFrame ) {
            g_FrameTicks += now - g_LastFrame;
            ++g_Frames;
        }
        g_LastFrame = now;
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
        if ( arg.starts_with( "dump" ) ) {
            const std::string name = arg.size() > 5 ? arg.substr( 5 ) : "strefy.tsv";
            return Dump( dir + name, 0.002 );
        }
        return "ERR usage: strefy on|off|reset|silnik|dump [file]";
    }
}

namespace Proby {
    int V[Count] = { 0, 1, 2, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0, 1, 0, 2, 1 };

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
