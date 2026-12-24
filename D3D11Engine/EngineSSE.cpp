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
    constexpr int kSwitchOctree = 15;
    constexpr int kSwitchLeafVobs = 16;
    constexpr int kSwitchVerify = 17;
    constexpr int kSwitchParticles = 18;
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

    struct MeshRay {
        MeshRay( const float* origin, const float* direction ) {
            for ( int i = 0; i < 3; ++i ) {
                Origin[i] = _mm_set1_ps( origin[i] );
                Direction[i] = _mm_set1_ps( direction[i] );
                WideOrigin[i] = _mm_cvtps_pd( Origin[i] );
                WideDirection[i] = _mm_cvtps_pd( Direction[i] );
            }
        }

        __m128d WideOrigin[3], WideDirection[3];
        __m128 Origin[3], Direction[3];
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
        slopes = _mm_cvtpd_ps( _mm_add_pd( _mm_add_pd( _mm_mul_pd( z, ray.WideDirection[2] ), _mm_mul_pd( y, ray.WideDirection[1] ) ), _mm_mul_pd( x, ray.WideDirection[0] ) ) );
        heights = _mm_cvtpd_ps( _mm_sub_pd( distance, _mm_add_pd( _mm_add_pd( _mm_mul_pd( y, ray.WideOrigin[1] ), _mm_mul_pd( z, ray.WideOrigin[2] ) ), _mm_mul_pd( x, ray.WideOrigin[0] ) ) ) );
    }

    __forceinline __m128 HitAlphas( __m128 slopes, __m128 heights ) {
        return _mm_cvtpd_ps( _mm_mul_pd( _mm_div_pd( _mm_set1_pd( 1.0 ), _mm_cvtps_pd( slopes ) ), _mm_cvtps_pd( heights ) ) );
    }

    __forceinline const int* KeptAxes( const float* normal ) {
        static constexpr int kKeptAxes[4][2] = { { 1, 2 }, { 2, 0 }, { 0, 1 }, { 0, 1 } };
        const auto* bits = reinterpret_cast<const unsigned int*>( normal );
        const unsigned int x = bits[0] & 0x7FFFFFFF, y = bits[1] & 0x7FFFFFFF, z = bits[2] & 0x7FFFFFFF;
        return kKeptAxes[static_cast<int>( x < y ) | static_cast<int>( std::max( x, y ) < z ) << 1];
    }

    __forceinline __m128 TwoAxes( const float* v, const int* axes ) {
        return _mm_unpacklo_ps( _mm_load_ss( v + axes[0] ), _mm_load_ss( v + axes[1] ) );
    }

    __forceinline bool IsInside( __m128 a, __m128 b, __m128 c, __m128 p ) {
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
        if ( _mm_movemask_pd( _mm_xor_pd( weights, _mm_unpacklo_pd( area, area ) ) ) ) return false;

        const __m128d inverse = _mm_div_sd( _mm_set_sd( 1.0 ), area );
        const __m128d scaled = _mm_cvtps_pd( _mm_cvtpd_ps( _mm_mul_pd( weights, _mm_unpacklo_pd( inverse, inverse ) ) ) );
        return _mm_cvtsd_f64( _mm_add_sd( _mm_unpackhi_pd( scaled, scaled ), scaled ) ) < 1.0;
    }

    void TracePart( const Mesh& mesh, const MeshPart& part, const MeshRay& ray, bool firstHit, float& nearest, const MeshPlane*& hitPlane, RayReport& report ) {
        const int count = part.NumTriangles;
        const MeshPlane* const planes = part.Planes;
        const MeshWedge* const wedges = part.Wedges;
        const auto positions = mesh.Positions;
        for ( int first = 0; first < count; first += 4 ) {
            const int left = count - first;
            const unsigned short* index = part.TrianglePlanes + first;
            unsigned short lastIndices[4];
            if ( left < 4 ) {
                for ( int i = 0; i < 4; ++i ) lastIndices[i] = index[std::min( i, left - 1 )];
                index = lastIndices;
            }

            __m128 slopesLow, slopesHigh, heightsLow, heightsHigh;
            MeasurePlanes( planes[index[0]], planes[index[1]], ray, slopesLow, heightsLow );
            MeasurePlanes( planes[index[2]], planes[index[3]], ray, slopesHigh, heightsHigh );
            const __m128 slopes = _mm_movelh_ps( slopesLow, slopesHigh );
            const __m128 heights = _mm_movelh_ps( heightsLow, heightsHigh );
            unsigned long candidates = _mm_movemask_ps( _mm_and_ps( _mm_and_ps( slopes, heights ), _mm_cmpnlt_ps( heights, slopes ) ) );
            if ( left < 4 ) candidates &= ( 1u << left ) - 1u;
            if ( !candidates ) continue;

            const __m128 alphas = _mm_movelh_ps( HitAlphas( slopesLow, heightsLow ), HitAlphas( slopesHigh, heightsHigh ) );
            if ( !firstHit ) candidates &= _mm_movemask_ps( _mm_cmplt_ps( alphas, _mm_set1_ps( nearest ) ) );
            alignas( 16 ) float points[3][4];
            for ( int i = 0; i < 3; ++i ) _mm_store_ps( points[i], _mm_add_ps( _mm_mul_ps( alphas, ray.Direction[i] ), ray.Origin[i] ) );

            while ( candidates ) {
                unsigned long lane;
                _BitScanForward( &lane, candidates );
                candidates &= candidates - 1;

                const MeshPlane& plane = planes[index[lane]];
                const int* axes = KeptAxes( plane.Normal );
                const MeshTriangle& triangle = part.Triangles[first + lane];
                const __m128 a = TwoAxes( positions[wedges[triangle.Wedges[0]].Position], axes );
                const __m128 b = TwoAxes( positions[wedges[triangle.Wedges[1]].Position], axes );
                const __m128 c = TwoAxes( positions[wedges[triangle.Wedges[2]].Position], axes );
                const __m128 p = _mm_unpacklo_ps( _mm_load_ss( points[axes[0]] + lane ), _mm_load_ss( points[axes[1]] + lane ) );
                if ( !IsInside( a, b, c, p ) ) continue;

                hitPlane = &plane;
                for ( int i = 0; i < 3; ++i ) report.Intersection[i] = points[i][lane];
                report.Hit = 1;
                if ( firstHit ) return;
                alignas( 16 ) float alpha[4];
                _mm_store_ps( alpha, alphas );
                nearest = alpha[lane];
                candidates &= _mm_movemask_ps( _mm_cmplt_ps( alphas, _mm_set1_ps( nearest ) ) );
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

    struct OctreeNode {
        const OctreeNode* Children[8];
        float Min[3];
        float Max[3];
        unsigned char Flags;
        unsigned char Unknown39[0x03];
        void* const* Polygons;
        int PolygonsAllocated;
        int NumPolygons;
    };
    static_assert( offsetof( OctreeNode, Min ) == 0x20 && offsetof( OctreeNode, Flags ) == 0x38 );
    static_assert( offsetof( OctreeNode, NumPolygons ) == 0x44 && sizeof( OctreeNode ) == 0x48 );
    constexpr unsigned char kOctreeLeaf = 0x04;

    const GrowArrayFn s_growPolygonArray = reinterpret_cast<GrowArrayFn>( 0x0053C260 );

    using CollectOctreePolygonsFn = void( __fastcall* )( void*, void*, PointerArray*, const OctreeNode* );
    constexpr unsigned int kCollectOctreePolygons = 0x0053AFF0;
    constexpr unsigned int kOctreeCalls[] = { 0x00531C2B, 0x00531ED7, 0x0053AFE0 };
    const CollectOctreePolygonsFn s_collectOctreePolygons = reinterpret_cast<CollectOctreePolygonsFn>( kCollectOctreePolygons );

    const float* const s_rayOrigin = reinterpret_cast<const float*>( 0x008D49B4 );
    const float* const s_rayEnd = reinterpret_cast<const float*>( 0x008D4950 );

    __m128 LoadPair( const float* v ) {
        return _mm_castpd_ps( _mm_load_sd( reinterpret_cast<const double*>( v ) ) );
    }

    __m128 LoadVector( const float* v ) {
        return _mm_movelh_ps( LoadPair( v ), _mm_load_ss( v + 2 ) );
    }

    __m128 Choose( __m128 mask, __m128 yes, __m128 no ) {
        return _mm_or_ps( _mm_and_ps( mask, yes ), _mm_andnot_ps( mask, no ) );
    }

    struct BoxRay {
        BoxRay( const float* origin, const float* end ) : Origin( LoadVector( origin ) ) {
            const __m128 direction = _mm_sub_ps( LoadVector( end ), Origin );
            const __m128 length = _mm_andnot_ps( _mm_set1_ps( -0.0f ), direction );
            Flat = _mm_and_ps( _mm_cmplt_ps( length, _mm_set1_ps( 0.0001f ) ), _mm_castsi128_ps( _mm_setr_epi32( -1, -1, -1, 0 ) ) );
            const __m128 directionZ = _mm_shuffle_ps( direction, direction, _MM_SHUFFLE( 2, 2, 2, 2 ) );
            const __m128 flatZ = _mm_shuffle_ps( Flat, Flat, _MM_SHUFFLE( 2, 2, 2, 2 ) );
            const __m128d one = _mm_set1_pd( 1.0 );
            InverseXY = _mm_andnot_pd( _mm_castps_pd( _mm_unpacklo_ps( Flat, Flat ) ), _mm_div_pd( one, _mm_cvtps_pd( direction ) ) );
            InverseZ = _mm_andnot_pd( _mm_castps_pd( flatZ ), _mm_div_pd( one, _mm_cvtps_pd( directionZ ) ) );
            OriginXY = _mm_cvtps_pd( Origin );
            OriginZ = _mm_cvtps_pd( _mm_shuffle_ps( Origin, Origin, _MM_SHUFFLE( 2, 2, 2, 2 ) ) );
        }

        __m128d OriginXY, OriginZ, InverseXY, InverseZ;
        __m128 Origin, Flat;
    };

    __forceinline bool Crosses( const BoxRay& ray, const OctreeNode& node ) {
        const __m128 minXY = LoadPair( node.Min );
        const __m128 maxXY = LoadPair( node.Max );
        const __m128 minMaxZ = _mm_unpacklo_ps( _mm_load_ss( node.Min + 2 ), _mm_load_ss( node.Max + 2 ) );
        const __m128 toMinXY = _mm_cvtpd_ps( _mm_mul_pd( _mm_sub_pd( _mm_cvtps_pd( minXY ), ray.OriginXY ), ray.InverseXY ) );
        const __m128 toMaxXY = _mm_cvtpd_ps( _mm_mul_pd( _mm_sub_pd( _mm_cvtps_pd( maxXY ), ray.OriginXY ), ray.InverseXY ) );
        const __m128 toMinMaxZ = _mm_cvtpd_ps( _mm_mul_pd( _mm_sub_pd( _mm_cvtps_pd( minMaxZ ), ray.OriginZ ), ray.InverseZ ) );
        const __m128 toMin = _mm_movelh_ps( toMinXY, toMinMaxZ );
        const __m128 toMax = _mm_shuffle_ps( toMaxXY, toMinMaxZ, _MM_SHUFFLE( 1, 1, 1, 0 ) );
        const __m128 nearSides = Choose( ray.Flat, _mm_set1_ps( -FLT_MAX ), _mm_min_ps( toMax, toMin ) );
        const __m128 farSides = Choose( ray.Flat, _mm_set1_ps( FLT_MAX ), _mm_max_ps( toMin, toMax ) );
        const __m128 entry = _mm_max_ss( nearSides, _mm_max_ss( _mm_shuffle_ps( nearSides, nearSides, _MM_SHUFFLE( 1, 1, 1, 1 ) ), _mm_movehl_ps( nearSides, nearSides ) ) );
        const __m128 leave = _mm_min_ss( farSides, _mm_min_ss( _mm_shuffle_ps( farSides, farSides, _MM_SHUFFLE( 1, 1, 1, 1 ) ), _mm_movehl_ps( farSides, farSides ) ) );

        const __m128 boxMin = _mm_movelh_ps( minXY, minMaxZ );
        const __m128 boxMax = _mm_shuffle_ps( maxXY, minMaxZ, _MM_SHUFFLE( 1, 1, 1, 0 ) );
        const __m128 outside = _mm_and_ps( ray.Flat, _mm_or_ps( _mm_cmplt_ps( ray.Origin, boxMin ), _mm_cmplt_ps( boxMax, ray.Origin ) ) );
        const __m128 entryAndZero = _mm_unpacklo_ps( entry, _mm_setzero_ps() );
        const __m128 reached = _mm_cmpge_ps( _mm_shuffle_ps( leave, _mm_set1_ps( 1.0f ), _MM_SHUFFLE( 0, 0, 0, 0 ) ), _mm_movelh_ps( entryAndZero, entryAndZero ) );
        return _mm_movemask_ps( _mm_andnot_ps( outside, reached ) ) == 0xF;
    }

    void CollectOctreePolygons( const BoxRay& ray, const OctreeNode& node, PointerArray& found ) {
        const bool leaf = ( node.Flags & kOctreeLeaf ) != 0;
        if ( leaf && node.NumPolygons <= 0 ) return;
        if ( !Crosses( ray, node ) ) return;
        if ( !leaf ) {
            for ( const OctreeNode* child : node.Children ) CollectOctreePolygons( ray, *child, found );
            return;
        }
        MakeRoom( found, node.NumPolygons, s_growPolygonArray );
        memcpy( found.Items + found.Count, node.Polygons, node.NumPolygons * sizeof( void* ) );
        found.Count += node.NumPolygons;
    }

    struct ParticleEmitter {
        unsigned char Unknown000[0x164];
        int Collision;
        unsigned char Unknown168[0xE0];
        int MovesWithEmitter;
        unsigned char Unknown24C[0x88];
        int DirectionFrame;
        unsigned char Unknown2D8[0x34];
        float Gravity[3];
        unsigned char Unknown318[0x40];
        int FlockMode;
    };
    static_assert( offsetof( ParticleEmitter, Collision ) == 0x164 && offsetof( ParticleEmitter, MovesWithEmitter ) == 0x248 );
    static_assert( offsetof( ParticleEmitter, DirectionFrame ) == 0x2D4 && offsetof( ParticleEmitter, Gravity ) == 0x30C );
    static_assert( offsetof( ParticleEmitter, FlockMode ) == 0x358 );

    struct ParticleEffect {
        unsigned char Unknown00[0x54];
        const ParticleEmitter* Emitter;
        float Box[6];
        void* Vob;
        int FramesSinceBoxUpdate;
        unsigned char Unknown78[0x18];
        float FrameTime;
    };
    static_assert( offsetof( ParticleEffect, Box ) == 0x58 && offsetof( ParticleEffect, FramesSinceBoxUpdate ) == 0x74 );
    static_assert( offsetof( ParticleEffect, FrameTime ) == 0x90 );

    struct Particle {
        Particle* Next;
        float LocalAndWorldPosition[6];
        float Velocity[3];
        float LifeSpan;
        float Alpha;
        float AlphaVelocity;
        float Size[2];
        float SizeVelocity[2];
        float Color[3];
        float ColorVelocity[3];
        void* Trail;
    };
    static_assert( offsetof( Particle, Velocity ) == 0x1C && offsetof( Particle, Alpha ) == 0x2C && offsetof( Particle, Color ) == 0x44 );
    static_assert( offsetof( Particle, Trail ) == 0x5C && sizeof( Particle ) == 0x60 );
    constexpr int kDirectionFollowsVob = 2;

    using UpdateParticleFn = void( __fastcall* )( ParticleEffect*, void*, Particle* );
    UpdateParticleFn s_updateParticle = reinterpret_cast<UpdateParticleFn>( 0x005AF500 );

    int& s_particleUpdates = *reinterpret_cast<int*>( 0x008D8E00 );
    const unsigned char& s_particleUpdatesReady = *reinterpret_cast<const unsigned char*>( 0x008D918C );

    void StorePair( float* v, __m128 pair ) {
        _mm_store_sd( reinterpret_cast<double*>( v ), _mm_castps_pd( pair ) );
    }

    void StoreVector( float* v, __m128 vector ) {
        StorePair( v, vector );
        _mm_store_ss( v + 2, _mm_movehl_ps( vector, vector ) );
    }

    bool HasPlainMotion( const ParticleEmitter& emitter, const Particle& particle ) {
        if ( emitter.DirectionFrame == kDirectionFollowsVob || emitter.FlockMode || emitter.MovesWithEmitter || particle.Trail ) return false;
        if ( !( s_particleUpdatesReady & 1 ) ) return false;
        return emitter.Collision <= 0 || ( ( s_particleUpdates + 1 ) & 4 );
    }

    void MoveParticle( ParticleEffect& effect, Particle& particle ) {
        ++s_particleUpdates;
        const __m128 time = _mm_set1_ps( effect.FrameTime );
        const __m128 velocity = LoadVector( particle.Velocity );
        const __m128 position = _mm_add_ps( _mm_mul_ps( velocity, time ), LoadVector( particle.LocalAndWorldPosition ) );
        StoreVector( particle.LocalAndWorldPosition, position );
        StoreVector( particle.LocalAndWorldPosition + 3, position );
        StoreVector( particle.Velocity, _mm_add_ps( _mm_mul_ps( LoadVector( effect.Emitter->Gravity ), time ), velocity ) );

        const __m128d fade = _mm_mul_sd( _mm_cvtps_pd( _mm_load_ss( &particle.AlphaVelocity ) ), _mm_cvtps_pd( time ) );
        _mm_store_ss( &particle.Alpha, _mm_cvtpd_ps( _mm_add_sd( fade, _mm_cvtps_pd( _mm_load_ss( &particle.Alpha ) ) ) ) );
        StorePair( particle.Size, _mm_add_ps( _mm_mul_ps( LoadPair( particle.SizeVelocity ), time ), LoadPair( particle.Size ) ) );
        StoreVector( particle.Color, _mm_add_ps( _mm_mul_ps( LoadVector( particle.ColorVelocity ), time ), LoadVector( particle.Color ) ) );

        if ( effect.FramesSinceBoxUpdate != 0 ) return;
        StoreVector( effect.Box, _mm_min_ps( position, LoadVector( effect.Box ) ) );
        StoreVector( effect.Box + 3, _mm_max_ps( position, LoadVector( effect.Box + 3 ) ) );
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
    Tally s_octreeTally{ "octree polygons" };
    Tally s_leafVobsTally{ "leaf vobs" };
    Tally s_particleTally{ "particles" };
    Tally* const s_tallies[] = { &s_meshTally, &s_octreeTally, &s_leafVobsTally, &s_particleTally };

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

    void VerifyCollectOctreePolygons( void* turbo, PointerArray* found, const OctreeNode* node ) {
        static PointerArray s_ours{};
        s_ours.Count = 0;
        CollectOctreePolygons( BoxRay( s_rayOrigin, s_rayEnd ), *node, s_ours );
        const int first = found->Count;
        s_collectOctreePolygons( turbo, nullptr, found, node );
        const int added = found->Count - first;
        const bool same = added == s_ours.Count && ( added == 0 || memcmp( found->Items + first, s_ours.Items, added * sizeof( void* ) ) == 0 );
        Count( s_octreeTally, same ? Match::Exact : Match::Different, [&] {
            return std::format( "octree {} box {} to {}, origin {}, end {}, engine: {} polygons, ours: {} polygons",
                static_cast<const void*>( node ), Text( node->Min ), Text( node->Max ), Text( s_rayOrigin ), Text( s_rayEnd ), added, s_ours.Count );
        } );
    }

    void __fastcall HookedCollectOctreePolygons( void* turbo, void*, PointerArray* found, const OctreeNode* node ) {
        ZoneScopedN( "zCRayTurbo::TraverseTree" );
        if ( Proby::V[kSwitchVerify] ) return VerifyCollectOctreePolygons( turbo, found, node );
        if ( Proby::V[kSwitchOctree] ) return CollectOctreePolygons( BoxRay( s_rayOrigin, s_rayEnd ), *node, *found );
        s_collectOctreePolygons( turbo, nullptr, found, node );
    }

    struct ParticleState {
        Particle Moved;
        float Box[6];
        int Updates;
    };

    ParticleState CaptureParticle( const ParticleEffect& effect, const Particle& particle ) {
        ParticleState state{ particle, {}, s_particleUpdates };
        memcpy( state.Box, effect.Box, sizeof( state.Box ) );
        return state;
    }

    void VerifyMoveParticle( ParticleEffect* effect, Particle* particle ) {
        const ParticleState before = CaptureParticle( *effect, *particle );
        MoveParticle( *effect, *particle );
        const ParticleState ours = CaptureParticle( *effect, *particle );
        *particle = before.Moved;
        memcpy( effect->Box, before.Box, sizeof( before.Box ) );
        s_particleUpdates = before.Updates;
        s_updateParticle( effect, nullptr, particle );
        const ParticleState engine = CaptureParticle( *effect, *particle );

        Match match = memcmp( &ours, &engine, sizeof( ours ) ) == 0 ? Match::Exact : Match::Close;
        if ( match == Match::Close ) {
            const auto* a = reinterpret_cast<const float*>( &ours );
            const auto* b = reinterpret_cast<const float*>( &engine );
            for ( size_t i = 0; i < sizeof( ours ) / sizeof( float ); ++i )
                if ( memcmp( a + i, b + i, sizeof( float ) ) != 0 && !IsClose( a[i], b[i] ) ) match = Match::Different;
        }
        Count( s_particleTally, match, [&] {
            return std::format( "effect {} time {}, position {}, velocity {}, alpha {} changing by {}, engine: position {} alpha {}, ours: position {} alpha {}",
                static_cast<const void*>( effect ), effect->FrameTime, Text( before.Moved.LocalAndWorldPosition ), Text( before.Moved.Velocity ),
                before.Moved.Alpha, before.Moved.AlphaVelocity, Text( engine.Moved.LocalAndWorldPosition ), engine.Moved.Alpha,
                Text( ours.Moved.LocalAndWorldPosition ), ours.Moved.Alpha );
        } );
    }

    void __fastcall HookedUpdateParticle( ParticleEffect* effect, void*, Particle* particle ) {
        const bool verify = Proby::V[kSwitchVerify] != 0;
        if ( ( !verify && !Proby::V[kSwitchParticles] ) || !HasPlainMotion( *effect->Emitter, *particle ) ) return s_updateParticle( effect, nullptr, particle );
        if ( verify ) VerifyMoveParticle( effect, particle );
        else MoveParticle( *effect, *particle );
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

    void RedirectCall( unsigned int call, unsigned int target, unsigned int hook, const char* name ) {
        int offset;
        memcpy( &offset, reinterpret_cast<const void*>( call + 1 ), sizeof( offset ) );
        if ( *reinterpret_cast<const unsigned char*>( call ) != 0xE8 || call + 5 + offset != target ) {
            Logging::Wrn( "EngineSSE: 0x{:08X} does not call {}, it stays as it is", call, name );
            return;
        }
        PatchCall( call, hook );
    }
}

#pragma float_control( pop )
#endif

void EngineSSE::Hook() {
#if defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER) && !defined(BUILD_SPACER_NET)
    Attach( &s_meshTraceRay, &HookedMeshTraceRay, "zCProgMeshProto::TraceRay", "\x83\xEC\x20\x8B\x54\x24\x30\x53\x8B\xD9"sv );
    for ( const unsigned int call : kOctreeCalls )
        RedirectCall( call, kCollectOctreePolygons, reinterpret_cast<unsigned int>( &HookedCollectOctreePolygons ), "zCRayTurbo::TraverseTree" );
    Attach( &s_collectLeafVobs, &HookedCollectLeafVobs, "zCBspLeaf::TraceRayCollectVobs", "\x83\xEC\x08\x53\x55\x8B\xE9\x8B\x45\x34"sv );
    Attach( &s_updateParticle, &HookedUpdateParticle, "zCParticleFX::UpdateParticle", "\x64\xA1\x00\x00\x00\x00\x6A\xFF\x68\xDE\x63\x80\x00"sv );
#endif
}
