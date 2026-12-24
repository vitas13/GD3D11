#include "EngineShortcuts.h"
#include "HookedFunctions.h"
#include "GothicAPI.h"
#include "zCVob.h"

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
}

void EngineShortcuts::Hook() {
    DetourAttachTyped( &ParticleBoxes::s_UpdateVisualDependencies, ParticleBoxes::HookedUpdateVisualDependencies );
    DetourAttachTyped( &ParticleBoxes::s_AdjustVob, ParticleBoxes::HookedAdjustVob );
}

void EngineShortcuts::Tick() {
    ParticleBoxes::LogStatistics();
}
#else
void EngineShortcuts::Hook() {}
void EngineShortcuts::Tick() {}
#endif
