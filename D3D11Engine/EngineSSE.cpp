#include "EngineSSE.h"
#include "HookedFunctions.h"

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <emmintrin.h>
#include <format>
#include <intrin.h>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#if defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER) && !defined(BUILD_SPACER_NET)
#pragma float_control( precise, on, push )

namespace {
    using namespace std::string_view_literals;

    constexpr int kSwitchMesh = 14;
    constexpr int kSwitchLeafVobs = 16;
    constexpr int kSwitchVerify = 17;
    constexpr DWORD kVerifyLogMs = 5000;

    constexpr int kRayWantNormal = 0x80;
    constexpr int kRaySkipTransparent = 0x100;
    constexpr int kRayTestWater = 0x200;
    constexpr int kRayTwoSided = 0x400;
    constexpr int kRayFirstHit = 0x1000;
    constexpr int kRayTestHelpers = 0x2000;

    constexpr int kMaterialGroupWater = 5;
    constexpr unsigned char kMaterialOpaque = 1;
    constexpr unsigned char kMaterialNoCollision = 0x10;
    constexpr unsigned char kTextureHasAlpha = 0x01;

    struct MeshTexture {
        unsigned char Unknown00[0x88];
        unsigned char Flags;
    };

    struct MeshMaterial {
        unsigned char Unknown00[0x34];
        const MeshTexture* Texture;
        unsigned char Unknown38[0x08];
        int Group;
        unsigned char Unknown44[0x2C];
        unsigned char Flags;
        unsigned char Unknown71[0x03];
        unsigned char AlphaFunc;
    };
    static_assert( offsetof( MeshMaterial, Texture ) == 0x34 && offsetof( MeshMaterial, Group ) == 0x40 );
    static_assert( offsetof( MeshMaterial, Flags ) == 0x70 && offsetof( MeshMaterial, AlphaFunc ) == 0x74 );

    struct MeshPlane {
        float Distance;
        float Normal[3];
    };
    static_assert( sizeof( MeshPlane ) == 0x10 );

    struct MeshTriangle {
        unsigned short Wedges[3];
    };
    static_assert( sizeof( MeshTriangle ) == 0x06 );

    struct MeshWedge {
        float Normal[3];
        float TexCoord[2];
        unsigned short Position;
    };
    static_assert( sizeof( MeshWedge ) == 0x18 && offsetof( MeshWedge, Position ) == 0x14 );

    struct MeshPart {
        const MeshMaterial* Material;
        const MeshTriangle* Triangles;
        int NumTriangles;
        const MeshWedge* Wedges;
        int NumWedges;
        const float* Colors;
        int NumColors;
        const unsigned short* TrianglePlanes;
        int NumTrianglePlanes;
        const MeshPlane* Planes;
        int NumPlanes;
        unsigned char Unknown2C[0x2C];
    };
    static_assert( offsetof( MeshPart, TrianglePlanes ) == 0x1C && offsetof( MeshPart, NumPlanes ) == 0x28 );
    static_assert( sizeof( MeshPart ) == 0x58 );

    struct Mesh {
        unsigned char Unknown00[0x34];
        const float( *Positions )[3];
        unsigned char Unknown38[0x6C];
        const MeshPart* Parts;
        int NumParts;
    };
    static_assert( offsetof( Mesh, Positions ) == 0x34 && offsetof( Mesh, Parts ) == 0xA4 && offsetof( Mesh, NumParts ) == 0xA8 );

    struct RayReport {
        int Hit;
        void* Vob;
        void* Polygon;
        float Intersection[3];
        float Normal[3];
        void* Vertex;
    };
    static_assert( offsetof( RayReport, Normal ) == 0x18 && sizeof( RayReport ) == 0x28 );

    using MeshTraceRayFn = int( __fastcall* )( const Mesh*, void*, const float*, const float*, int, RayReport* );
    MeshTraceRayFn s_meshTraceRay = reinterpret_cast<MeshTraceRayFn>( 0x005C81A0 );

    __m128 LoadVector( const float* v ) {
        return _mm_movelh_ps( _mm_castpd_ps( _mm_load_sd( reinterpret_cast<const double*>( v ) ) ), _mm_load_ss( v + 2 ) );
    }

    __m128d Widen( float v ) {
        return _mm_cvtps_pd( _mm_set1_ps( v ) );
    }

    struct MeshRay {
        MeshRay( const float* origin, const float* direction )
            : OriginX( Widen( origin[0] ) ), OriginY( Widen( origin[1] ) ), OriginZ( Widen( origin[2] ) )
            , DirectionX( Widen( direction[0] ) ), DirectionY( Widen( direction[1] ) ), DirectionZ( Widen( direction[2] ) )
            , Origin( LoadVector( origin ) ), Direction( LoadVector( direction ) ) {}

        __m128d OriginX, OriginY, OriginZ;
        __m128d DirectionX, DirectionY, DirectionZ;
        __m128 Origin, Direction;
    };

    bool IsTraced( const MeshPart& part, int flags ) {
        if ( part.NumPlanes <= 0 ) return false;
        const MeshMaterial& material = *part.Material;
        if ( material.Group == kMaterialGroupWater ) {
            if ( !( flags & kRayTestWater ) ) return false;
        } else if ( flags & kRaySkipTransparent ) {
            if ( material.AlphaFunc != kMaterialOpaque ) return false;
            if ( material.Texture && ( material.Texture->Flags & kTextureHasAlpha ) ) return false;
        }
        return !( material.Flags & kMaterialNoCollision );
    }

    __forceinline void MeasurePlanes( const MeshPlane& a, const MeshPlane& b, const MeshRay& ray, __m128& slopes, __m128& heights ) {
        const __m128 planeA = _mm_loadu_ps( &a.Distance );
        const __m128 planeB = _mm_loadu_ps( &b.Distance );
        const __m128 low = _mm_unpacklo_ps( planeA, planeB );
        const __m128 high = _mm_unpackhi_ps( planeA, planeB );
        const __m128d distance = _mm_cvtps_pd( low );
        const __m128d x = _mm_cvtps_pd( _mm_movehl_ps( low, low ) );
        const __m128d y = _mm_cvtps_pd( high );
        const __m128d z = _mm_cvtps_pd( _mm_movehl_ps( high, high ) );
        slopes = _mm_cvtpd_ps( _mm_add_pd( _mm_add_pd( _mm_mul_pd( z, ray.DirectionZ ), _mm_mul_pd( y, ray.DirectionY ) ), _mm_mul_pd( x, ray.DirectionX ) ) );
        heights = _mm_cvtpd_ps( _mm_sub_pd( distance, _mm_add_pd( _mm_add_pd( _mm_mul_pd( y, ray.OriginY ), _mm_mul_pd( z, ray.OriginZ ) ), _mm_mul_pd( x, ray.OriginX ) ) ) );
    }

    __forceinline __m128 TwoAxes( const float* v, const int* axes ) {
        return _mm_unpacklo_ps( _mm_load_ss( v + axes[0] ), _mm_load_ss( v + axes[1] ) );
    }

    __forceinline unsigned int Magnitude( float v ) {
        return std::bit_cast<unsigned int>( v ) & 0x7FFFFFFF;
    }

    __forceinline bool IsInside( const Mesh& mesh, const MeshPart& part, const MeshTriangle& triangle, const float* normal, const float* point ) {
        static constexpr int kKeptAxes[3][2] = { { 1, 2 }, { 2, 0 }, { 0, 1 } };
        const unsigned int x = Magnitude( normal[0] ), y = Magnitude( normal[1] ), z = Magnitude( normal[2] );
        const int* axes = kKeptAxes[( x < y ? y : x ) < z ? 2 : ( x < y ? 1 : 0 )];

        const __m128 a = TwoAxes( mesh.Positions[part.Wedges[triangle.Wedges[0]].Position], axes );
        const __m128 b = TwoAxes( mesh.Positions[part.Wedges[triangle.Wedges[1]].Position], axes );
        const __m128 c = TwoAxes( mesh.Positions[part.Wedges[triangle.Wedges[2]].Position], axes );
        const __m128 p = TwoAxes( point, axes );

        const __m128d corner = _mm_cvtps_pd( c );
        const __m128d toA = _mm_sub_pd( _mm_cvtps_pd( a ), corner );
        const __m128d toB = _mm_cvtps_pd( _mm_sub_ps( b, c ) );
        const __m128d toP = _mm_sub_pd( _mm_cvtps_pd( p ), corner );
        const __m128d toBSwapped = _mm_shuffle_pd( toB, toB, 1 );

        const __m128d crossAB = _mm_mul_pd( toA, toBSwapped );
        const __m128d crossPB = _mm_mul_pd( toP, toBSwapped );
        const __m128d crossPA = _mm_mul_pd( _mm_shuffle_pd( toP, toP, 1 ), toA );
        const __m128d area = _mm_sub_sd( crossAB, _mm_unpackhi_pd( crossAB, crossAB ) );
        const __m128d weights = _mm_sub_pd( _mm_unpacklo_pd( crossPB, crossPA ), _mm_unpackhi_pd( crossPB, crossPA ) );

        const int areaSign = _mm_movemask_pd( area ) & 1;
        if ( _mm_movemask_pd( weights ) != areaSign * 3 ) return false;
        if ( _mm_movemask_pd( _mm_cmpeq_sd( area, _mm_setzero_pd() ) ) & 1 ) return false;

        const __m128d inverse = _mm_div_sd( _mm_set_sd( 1.0 ), area );
        const __m128d scaled = _mm_cvtps_pd( _mm_cvtpd_ps( _mm_mul_pd( weights, _mm_unpacklo_pd( inverse, inverse ) ) ) );
        const __m128d sum = _mm_add_sd( _mm_unpackhi_pd( scaled, scaled ), scaled );
        return ( _mm_movemask_pd( _mm_cmplt_sd( sum, _mm_set_sd( 1.0 ) ) ) & 1 ) != 0;
    }

    void TracePart( const Mesh& mesh, const MeshPart& part, const MeshRay& ray, bool firstHit, float& nearest, const MeshPlane*& hitPlane, RayReport& report ) {
        const int count = part.NumTriangles;
        for ( int first = 0; first < count; first += 4 ) {
            const int left = count - first;
            const unsigned short* index = part.TrianglePlanes + first;
            const MeshPlane* planes[4] = {
                part.Planes + index[0],
                part.Planes + index[left > 1 ? 1 : 0],
                part.Planes + index[left > 2 ? 2 : 0],
                part.Planes + index[left > 3 ? 3 : 0]
            };

            __m128 slopesLow, slopesHigh, heightsLow, heightsHigh;
            MeasurePlanes( *planes[0], *planes[1], ray, slopesLow, heightsLow );
            MeasurePlanes( *planes[2], *planes[3], ray, slopesHigh, heightsHigh );
            const __m128 slopes = _mm_movelh_ps( slopesLow, slopesHigh );
            const __m128 heights = _mm_movelh_ps( heightsLow, heightsHigh );

            const __m128 crossed = _mm_and_ps( _mm_and_ps( slopes, heights ), _mm_cmpnlt_ps( heights, slopes ) );
            unsigned long candidates = static_cast<unsigned long>( _mm_movemask_ps( crossed ) );
            if ( left < 4 ) candidates &= ( 1u << left ) - 1u;
            if ( !candidates ) continue;

            alignas( 16 ) float slope[4], height[4], point[4];
            _mm_store_ps( slope, slopes );
            _mm_store_ps( height, heights );
            for ( ; candidates; candidates &= candidates - 1 ) {
                unsigned long lane;
                _BitScanForward( &lane, candidates );
                const __m128d inverse = _mm_div_sd( _mm_set_sd( 1.0 ), _mm_cvtss_sd( _mm_setzero_pd(), _mm_load_ss( slope + lane ) ) );
                const __m128 alpha = _mm_cvtsd_ss( _mm_setzero_ps(), _mm_mul_sd( inverse, _mm_cvtss_sd( _mm_setzero_pd(), _mm_load_ss( height + lane ) ) ) );
                if ( !firstHit && !( _mm_cvtss_f32( alpha ) < nearest ) ) continue;

                _mm_store_ps( point, _mm_add_ps( _mm_mul_ps( _mm_shuffle_ps( alpha, alpha, 0 ), ray.Direction ), ray.Origin ) );
                if ( !IsInside( mesh, part, part.Triangles[first + lane], planes[lane]->Normal, point ) ) continue;

                hitPlane = planes[lane];
                memcpy( report.Intersection, point, sizeof( report.Intersection ) );
                report.Hit = 1;
                if ( firstHit ) return;
                nearest = _mm_cvtss_f32( alpha );
            }
        }
    }

    int TraceMesh( const Mesh& mesh, const float* origin, const float* direction, int flags, RayReport& report ) {
        report.Hit = 0;
        report.Polygon = nullptr;
        const MeshRay ray( origin, direction );
        const MeshPlane* hitPlane = nullptr;
        float nearest = 999.0f;
        for ( int i = 0; i < mesh.NumParts; ++i ) {
            if ( IsTraced( mesh.Parts[i], flags ) ) TracePart( mesh, mesh.Parts[i], ray, ( flags & kRayFirstHit ) != 0, nearest, hitPlane, report );
        }
        if ( report.Hit && ( flags & kRayWantNormal ) ) memcpy( report.Normal, hitPlane->Normal, sizeof( report.Normal ) );
        return report.Hit;
    }

    struct PointerArray {
        void** Items;
        int Allocated;
        int Count;
    };
    static_assert( sizeof( PointerArray ) == 0x0C );

    struct RayBox {
        float Min[3];
        float Max[3];
    };

    struct LeafVob {
        unsigned char Unknown00[0x2C];
        int LastRay;
        unsigned char Unknown30[0x4C];
        float MinMax[6];
    };
    static_assert( offsetof( LeafVob, LastRay ) == 0x2C && offsetof( LeafVob, MinMax ) == 0x7C );

    struct BspLeaf {
        unsigned char Unknown00[0x2C];
        LeafVob* const* Vobs;
        int VobsAllocated;
        int NumVobs;
    };
    static_assert( offsetof( BspLeaf, Vobs ) == 0x2C && offsetof( BspLeaf, NumVobs ) == 0x34 );

    using GrowArrayFn = void( __fastcall* )( PointerArray*, void*, int );
    const GrowArrayFn s_growVobArray = reinterpret_cast<GrowArrayFn>( 0x00418540 );

    using CollectLeafVobsFn = void( __fastcall* )( const BspLeaf*, PointerArray*, const RayBox*, int );
    CollectLeafVobsFn s_collectLeafVobs = reinterpret_cast<CollectLeafVobsFn>( 0x00531720 );

    int& s_rayStamp = *reinterpret_cast<int*>( 0x0089FE94 );
    int& s_vobsNearRays = *reinterpret_cast<int*>( 0x008D495C );

    void MakeRoom( PointerArray& list, int count, GrowArrayFn grow ) {
        while ( list.Allocated < list.Count + count ) grow( &list, nullptr, list.Allocated < 16 ? 16 : list.Allocated / 2 );
    }

    void CollectLeafVobs( const BspLeaf& leaf, PointerArray& found, const RayBox& box ) {
        const int count = leaf.NumVobs;
        if ( count <= 0 ) return;
        s_vobsNearRays += count;
        const int stamp = s_rayStamp;
        constexpr float kInfinity = std::numeric_limits<float>::infinity();
        const __m128 upper = _mm_setr_ps( box.Max[0], box.Max[1], box.Max[2], kInfinity );
        const __m128 lower = _mm_setr_ps( -kInfinity, box.Min[0], box.Min[1], box.Min[2] );
        for ( int i = 0; i < count; ++i ) {
            LeafVob* vob = leaf.Vobs[i];
            if ( vob->LastRay == stamp ) continue;
            const __m128 below = _mm_cmple_ps( _mm_loadu_ps( vob->MinMax ), upper );
            const __m128 above = _mm_cmple_ps( lower, _mm_loadu_ps( vob->MinMax + 2 ) );
            if ( _mm_movemask_ps( _mm_and_ps( below, above ) ) != 0xF ) continue;
            MakeRoom( found, 1, s_growVobArray );
            found.Items[found.Count++] = vob;
            vob->LastRay = stamp;
        }
    }

    enum class Match { Exact, Close, Different };

    struct Tally {
        const char* Name;
        unsigned int Calls = 0;
        unsigned int Inexact = 0;
        unsigned int Different = 0;
        std::string FirstDifference;
    };

    Tally s_meshTally{ "mesh triangles" };
    Tally s_leafVobsTally{ "leaf vobs" };
    Tally* const s_tallies[] = { &s_meshTally, &s_leafVobsTally };

    void LogTallies() {
        static DWORD s_logged = GetTickCount();
        const DWORD now = GetTickCount();
        if ( now - s_logged < kVerifyLogMs ) return;
        s_logged = now;
        for ( const Tally* tally : s_tallies ) {
            if ( !tally->Calls ) continue;
            Logging::Inf( "EngineSSE verify, {}: {} calls, {} not bit-identical, {} different{}{}", tally->Name, tally->Calls,
                tally->Inexact, tally->Different, tally->Different ? "; first: " : "", tally->FirstDifference );
        }
    }

    unsigned short FpuControlWord() {
        unsigned short control = 0;
        __asm fnstcw control
        return control;
    }

    template<class Describe>
    void Count( Tally& tally, Match match, Describe describe ) {
        ++tally.Calls;
        if ( match != Match::Exact ) ++tally.Inexact;
        if ( match == Match::Different && ++tally.Different == 1 )
            tally.FirstDifference = std::format( "x87 control 0x{:04X}, {}", FpuControlWord(), describe() );
        LogTallies();
    }

    bool IsClose( float a, float b ) {
        return std::fabs( a - b ) <= 1e-5f * std::max( std::fabs( a ), std::fabs( b ) ) + 1e-6f;
    }

    std::string Text( const float* v ) {
        return std::format( "({}, {}, {})", v[0], v[1], v[2] );
    }

    float HitAlpha( const RayReport& report, const float* origin, const float* direction ) {
        int axis = 0;
        for ( int i = 1; i < 3; ++i )
            if ( std::fabs( direction[i] ) > std::fabs( direction[axis] ) ) axis = i;
        return direction[axis] != 0.0f ? ( report.Intersection[axis] - origin[axis] ) / direction[axis] : 0.0f;
    }

    int VerifyMeshTraceRay( const Mesh* mesh, const float* origin, const float* direction, int flags, RayReport* report ) {
        RayReport ours = *report;
        const int ourResult = TraceMesh( *mesh, origin, direction, flags, ours );
        const int result = s_meshTraceRay( mesh, nullptr, origin, direction, flags, report );

        Match match = Match::Different;
        if ( ourResult == result && memcmp( &ours, report, sizeof( ours ) ) == 0 ) {
            match = Match::Exact;
        } else if ( ourResult == result && ours.Hit == report->Hit && ours.Polygon == report->Polygon
            && memcmp( ours.Normal, report->Normal, sizeof( ours.Normal ) ) == 0
            && IsClose( HitAlpha( ours, origin, direction ), HitAlpha( *report, origin, direction ) ) ) {
            match = Match::Close;
        }
        Count( s_meshTally, match, [&] {
            return std::format( "mesh {} with {} parts, flags 0x{:X}, origin {}, ray {}, engine: hit {} at {} normal {}, ours: hit {} at {} normal {}",
                static_cast<const void*>( mesh ), mesh->NumParts, flags, Text( origin ), Text( direction ),
                result, Text( report->Intersection ), Text( report->Normal ), ourResult, Text( ours.Intersection ), Text( ours.Normal ) );
        } );
        return result;
    }

    int __fastcall HookedMeshTraceRay( const Mesh* mesh, void*, const float* origin, const float* direction, int flags, RayReport* report ) {
        ZoneScopedN( "zCProgMeshProto::TraceRay" );
        if ( flags & kRayTwoSided ) return s_meshTraceRay( mesh, nullptr, origin, direction, flags, report );
        if ( Proby::V[kSwitchVerify] ) return VerifyMeshTraceRay( mesh, origin, direction, flags, report );
        if ( Proby::V[kSwitchMesh] ) return TraceMesh( *mesh, origin, direction, flags, *report );
        return s_meshTraceRay( mesh, nullptr, origin, direction, flags, report );
    }

    void VerifyCollectLeafVobs( const BspLeaf* leaf, PointerArray* found, const RayBox* box, int flags ) {
        static PointerArray s_ours{};
        static std::vector<int> s_stamps;
        const int count = std::max( leaf->NumVobs, 0 );
        s_stamps.resize( count );
        for ( int i = 0; i < count; ++i ) s_stamps[i] = leaf->Vobs[i]->LastRay;
        const int vobsNearRays = s_vobsNearRays;
        s_ours.Count = 0;
        CollectLeafVobs( *leaf, s_ours, *box );
        const int ourVobsNearRays = s_vobsNearRays;
        s_vobsNearRays = vobsNearRays;
        for ( int i = 0; i < count; ++i ) leaf->Vobs[i]->LastRay = s_stamps[i];

        const int first = found->Count;
        s_collectLeafVobs( leaf, found, box, flags );
        const int added = found->Count - first;
        const bool same = added == s_ours.Count && ourVobsNearRays == s_vobsNearRays
            && ( added == 0 || memcmp( found->Items + first, s_ours.Items, added * sizeof( void* ) ) == 0 );
        Count( s_leafVobsTally, same ? Match::Exact : Match::Different, [&] {
            return std::format( "leaf {} with {} vobs, flags 0x{:X}, box {} to {}, engine: {} vobs, ours: {} vobs",
                static_cast<const void*>( leaf ), count, flags, Text( box->Min ), Text( box->Max ), added, s_ours.Count );
        } );
    }

    void __fastcall HookedCollectLeafVobs( const BspLeaf* leaf, PointerArray* found, const RayBox* box, int flags ) {
        if ( flags & kRayTestHelpers ) return s_collectLeafVobs( leaf, found, box, flags );
        if ( Proby::V[kSwitchVerify] ) return VerifyCollectLeafVobs( leaf, found, box, flags );
        if ( Proby::V[kSwitchLeafVobs] ) return CollectLeafVobs( *leaf, *found, *box );
        s_collectLeafVobs( leaf, found, box, flags );
    }

    template<class Function>
    void Attach( Function* original, Function hook, const char* name, std::string_view prologue ) {
        const auto* code = reinterpret_cast<const unsigned char*>( *original );
        const bool alreadyHooked = code[0] == 0xE9 || ( code[0] == 0xFF && code[1] == 0x25 );
        if ( !alreadyHooked && memcmp( code, prologue.data(), prologue.size() ) != 0 ) {
            Logging::Wrn( "EngineSSE: the code of {} is not the original one, it stays as it is", name );
            return;
        }
        DetourAttachTyped( original, hook );
    }
}

#pragma float_control( pop )
#endif

void EngineSSE::Hook() {
#if defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER) && !defined(BUILD_SPACER_NET)
    Attach( &s_meshTraceRay, &HookedMeshTraceRay, "zCProgMeshProto::TraceRay", "\x83\xEC\x20\x8B\x54\x24\x30\x53\x8B\xD9"sv );
    Attach( &s_collectLeafVobs, &HookedCollectLeafVobs, "zCBspLeaf::TraceRayCollectVobs", "\x83\xEC\x08\x53\x55\x8B\xE9\x8B\x45\x34"sv );
#endif
}
