#include "EngineShortcuts.h"
#include "HookedFunctions.h"
#include "EngineLifetime.h"
#include "GothicAPI.h"
#include "zCParticleFX.h"
#include "zCTimer.h"
#include "zCVob.h"

#include <cfloat>

#if defined( BUILD_GOTHIC_2_6_fix ) && !defined( BUILD_SPACER ) && !defined( BUILD_SPACER_NET )
namespace {
    template<typename T>
    T& At( const void* object, size_t offset ) {
        return *reinterpret_cast<T*>( reinterpret_cast<uintptr_t>( object ) + offset );
    }

    namespace ParticleBoxes {
        constexpr DWORD kUpdateVisualDependencies = 0x00602B20;
        constexpr DWORD kAdjustVob = 0x005310A0;
        constexpr DWORD kCorrectTrafo = 0x0061D040;
        constexpr DWORD kParticleGetBBox3D = 0x005AEFA0;

        constexpr size_t kVobLeafCount = 0x38;
        constexpr size_t kVobVisual = 0xC8;
        constexpr size_t kVobMovementMode = 0x108;
        constexpr size_t kVobMovementHints = 0x10C;
        constexpr size_t kVobCollisionClass = 0x118;
        constexpr size_t kVobCollisionObject = 0x11C;
        constexpr size_t kVtblGetBBox3D = 0x18;
        constexpr size_t kVtblEndMovement = 0x40;
        constexpr BYTE kMovementModeMask = 0x03;
        constexpr BYTE kInsideEndMovement = 0x08;
        constexpr WORD kLightColorsDirty = 0x0C00;
        constexpr DWORD kStatisticsPeriod = 10000;

        static_assert( sizeof( zTBBox3D ) == 24 );

        using UpdateVisualDependenciesFn = void( __thiscall* )( zCVob*, int );
        using AdjustVobFn = void( __thiscall* )( void*, zCVob* );
        using CorrectTrafoFn = void( __thiscall* )( zCVob* );
        using GetBBox3DFn = zTBBox3D* ( __thiscall* )( void*, zTBBox3D* );

        UpdateVisualDependenciesFn s_UpdateVisualDependencies = reinterpret_cast<UpdateVisualDependenciesFn>( kUpdateVisualDependencies );
        AdjustVobFn s_AdjustVob = reinterpret_cast<AdjustVobFn>( kAdjustVob );

        struct Link {
            const void* Vob = nullptr;
            zTBBox3D Box = {};
        };

        struct Statistics {
            DWORD Since = 0;
            unsigned Updates = 0;
            unsigned Skipped = 0;
            unsigned LinksKept = 0;
        };

        Link s_KeptLink;
        Statistics s_Statistics;

        bool RestsInUnchangedBox( zCVob* vob ) {
            void* visual = At<void*>( vob, kVobVisual );
            if ( !visual || !vob->GetHomeWorld() || vob->GetVobType() == zVOB_TYPE_LIGHT ) return false;
            if ( At<int>( vob, kVobLeafCount ) <= 0 || ( At<BYTE>( vob, kVobMovementMode ) & kMovementModeMask ) ) return false;
            if ( At<BYTE>( vob, kVobMovementHints ) & kInsideEndMovement ) return false;
            const GetBBox3DFn getBBox3D = At<GetBBox3DFn>( At<void*>( visual, 0 ), kVtblGetBBox3D );
            if ( reinterpret_cast<DWORD>( getBBox3D ) != kParticleGetBBox3D ) return false;
            ++s_Statistics.Updates;
            zTBBox3D box;
            getBBox3D( visual, &box );
            return memcmp( &box, &vob->GetBBox(), sizeof( box ) ) == 0;
        }

        bool MovesNothingElse( zCVob* vob ) {
            const zTVobFlags flags = vob->GetFlags();
            const zCTree<zCVob>* node = vob->GetVobTreeNode();
            return !flags.CollDetectionStatic && !flags.CollDetectionDynamic
                && ( !node || !node->FirstChild )
                && At<void*>( vob, kVobCollisionClass ) && !At<void*>( vob, kVobCollisionObject )
                && At<DWORD>( At<void*>( vob, 0 ), kVtblEndMovement ) == GothicMemoryLocations::zCVob::EndMovement;
        }

        void __fastcall HookedUpdateVisualDependencies( zCVob* vob, void*, int transformChanged ) {
            if ( !Proby::V[10] ) {
                s_UpdateVisualDependencies( vob, transformChanged );
                return;
            }
            ZoneScopedN( "EngineShortcuts::UpdateVisualDependencies" );
            if ( !RestsInUnchangedBox( vob ) ) {
                s_UpdateVisualDependencies( vob, transformChanged );
                return;
            }
            if ( !transformChanged && MovesNothingElse( vob ) ) {
                reinterpret_cast<CorrectTrafoFn>( kCorrectTrafo )( vob );
                At<WORD>( vob, GothicMemoryLocations::zCVob::Offset_Flags ) |= kLightColorsDirty;
                ++s_Statistics.Skipped;
                return;
            }
            const Link outer = s_KeptLink;
            s_KeptLink = { vob, vob->GetBBox() };
            s_UpdateVisualDependencies( vob, transformChanged );
            s_KeptLink = outer;
        }

        void __fastcall HookedAdjustVob( void* tree, void*, zCVob* vob ) {
            if ( vob == s_KeptLink.Vob && At<int>( vob, kVobLeafCount ) > 0
                && memcmp( &vob->GetBBox(), &s_KeptLink.Box, sizeof( zTBBox3D ) ) == 0 ) {
                ++s_Statistics.LinksKept;
                return;
            }
            s_AdjustVob( tree, vob );
        }

        void LogStatistics() {
            const DWORD now = GetTickCount();
            if ( Proby::V[10] != 2 ) {
                s_Statistics = { now };
                return;
            }
            const DWORD elapsed = now - s_Statistics.Since;
            if ( elapsed < kStatisticsPeriod ) return;
            const unsigned full = s_Statistics.Updates - s_Statistics.Skipped - s_Statistics.LinksKept;
            Logging::Inf( "Particle boxes in {} ms: {} updates, {} skipped, {} without relinking, {} in full",
                elapsed, s_Statistics.Updates, s_Statistics.Skipped, s_Statistics.LinksKept, full );
            s_Statistics = { now };
        }
    }

    namespace FarParticles {
        constexpr DWORD kListTickCall = 0x005AD658;
        constexpr unsigned kInterval = 8;
        constexpr float kMargin = 1000.0f;

        struct Waiting {
            float Time = 0.0f;
            unsigned Frames = 0;
            unsigned Pass = 0;
        };

        gtl::flat_hash_map<const void*, Waiting> s_Waiting;
        const void* s_Ticked = nullptr;
        DWORD s_PassTime = 0;
        unsigned s_Pass = 0;
        unsigned s_NextPhase = 0;

        XMVECTOR XM_CALLCONV BoxDistanceSq( const zTBBox3D& box, FXMVECTOR point ) {
            const XMVECTOR low = XMLoadFloat3( &box.Min );
            const XMVECTOR high = XMLoadFloat3( &box.Max );
            if ( !XMVector3LessOrEqual( low, high ) ) return XMVectorReplicate( FLT_MAX );
            const XMVECTOR outside = XMVectorMax( XMVectorSubtract( low, point ), XMVectorSubtract( point, high ) );
            return XMVector3LengthSq( XMVectorMax( outside, XMVectorZero() ) );
        }

        bool IsOutOfRange( zCParticleFX* fx ) {
            const zCVob* vob = fx->GetConnectedVob();
            if ( !vob || vob->GetSleepingMode() ) return false;
            const float range = Engine::GAPI->GetRendererState().RendererSettings.VisualFXDrawRadius + kMargin;
            const XMVECTOR rangeSq = XMVectorReplicate( range * range );
            const XMVECTOR camera = Engine::GAPI->GetCameraPositionXM();
            return XMVector3Greater( XMVector3LengthSq( XMVectorSubtract( vob->GetPositionWorldXM(), camera ) ), rangeSq )
                && XMVector3Greater( BoxDistanceSq( vob->GetBBox(), camera ), rangeSq );
        }

        void TickOver( zCParticleFX* fx, float time ) {
            zCTimer* timer = zCTimer::GetTimer();
            const float frameTime = timer->frameTimeFloat;
            timer->frameTimeFloat = time;
            fx->UpdateTime();
            s_Ticked = fx;
            fx->UpdateParticleFX();
            timer->frameTimeFloat = frameTime;
            if ( s_Ticked ) fx->UpdateTime();
            s_Ticked = nullptr;
        }

        void __fastcall TickListed( zCParticleFX* fx ) {
            if ( !Proby::V[11] ) {
                fx->UpdateParticleFX();
                return;
            }
            ZoneScopedN( "EngineShortcuts::TickListedParticle" );
            const zCTimer* timer = zCTimer::GetTimer();
            if ( timer->totalTime != s_PassTime ) {
                s_PassTime = timer->totalTime;
                ++s_Pass;
            }
            const void* const key = fx;
            auto entry = s_Waiting.find( key );
            const bool waited = entry != s_Waiting.end() && entry->second.Time > 0.0f && entry->second.Pass + 1 == s_Pass;
            const float time = waited ? entry->second.Time + timer->frameTimeFloat : timer->frameTimeFloat;
            if ( IsOutOfRange( fx ) ) {
                if ( entry == s_Waiting.end() )
                    entry = s_Waiting.try_emplace( key, Waiting{ 0.0f, s_NextPhase++ % kInterval, 0 } ).first;
                Waiting& waiting = entry->second;
                waiting.Pass = s_Pass;
                if ( ++waiting.Frames < kInterval ) {
                    waiting.Time = time;
                    return;
                }
                waiting.Frames = 0;
                waiting.Time = 0.0f;
            } else if ( entry != s_Waiting.end() ) {
                s_Waiting.erase( entry );
            }
            if ( waited ) TickOver( fx, time );
            else fx->UpdateParticleFX();
        }

        void Forget( const void* fx ) {
            s_Waiting.erase( fx );
            if ( s_Ticked == fx ) s_Ticked = nullptr;
        }
    }

    namespace MovementRays {
        constexpr DWORD kPathRayCall = 0x005511E6;
        constexpr DWORD kTraceRayNearestHit = 0x00621FA0;

        using TraceRayNearestHitFn = int( __fastcall* )( void*, const XMFLOAT3*, const XMFLOAT3*, zCVob*, int );

        bool IsZero( const XMFLOAT3* ray ) {
            return ( ( At<DWORD>( ray, 0 ) | At<DWORD>( ray, 4 ) | At<DWORD>( ray, 8 ) ) & 0x7FFFFFFF ) == 0;
        }

        int __fastcall TracePath( void* world, const XMFLOAT3* origin, const XMFLOAT3* ray, zCVob* ignored, int flags ) {
            if ( Proby::V[12] && IsZero( ray ) ) return 0;
            return reinterpret_cast<TraceRayNearestHitFn>( kTraceRayNearestHit )( world, origin, ray, ignored, flags );
        }
    }
}

void EngineShortcuts::Hook() {
    DetourAttachTyped( &ParticleBoxes::s_UpdateVisualDependencies, ParticleBoxes::HookedUpdateVisualDependencies );
    DetourAttachTyped( &ParticleBoxes::s_AdjustVob, ParticleBoxes::HookedAdjustVob );
    PatchCall( FarParticles::kListTickCall, reinterpret_cast<DWORD>( &FarParticles::TickListed ) );
    PatchCall( MovementRays::kPathRayCall, reinterpret_cast<DWORD>( &MovementRays::TracePath ) );
    EngineLifetime::Subscribe( EngineLifetime::Kind::ParticleFX, 200, "EngineShortcuts",
        []( EngineLifetime::Event, void* object, EngineLifetime::Handle, void* ) { FarParticles::Forget( object ); } );
}

void EngineShortcuts::Tick() {
    ParticleBoxes::LogStatistics();
    if ( !Proby::V[11] && !FarParticles::s_Waiting.empty() ) FarParticles::s_Waiting.clear();
}

void EngineShortcuts::ForgetWorld() {
    FarParticles::s_Waiting.clear();
}
#else
void EngineShortcuts::Hook() {}
void EngineShortcuts::Tick() {}
void EngineShortcuts::ForgetWorld() {}
#endif
