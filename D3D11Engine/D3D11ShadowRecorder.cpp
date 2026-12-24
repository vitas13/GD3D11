#include "pch.h"
#include "D3D11ShadowRecorder.h"

#include <algorithm>
#include <cstring>

#include "D3D11GraphicsEngine.h"
#include "D3D11PShader.h"
#include "D3D11PipelineStates.h"
#include "D3D11ShaderManager.h"
#include "D3D11SkeletalPoseCache.h"
#include "D3D11Texture.h"
#include "D3D11VShader.h"
#include "D3D11VertexBuffer.h"
#include "Engine.h"
#include "FloatingVobs.h"
#include "GSky.h"
#include "HookExceptionFilter.h"
#include "MaterialFx.h"
#include "SkeletalNodeAttachments.h"
#include "SnowTracks.h"
#include "WorldConverter.h"
#include "WorldMeshSection.h"
#include "WorldObjects.h"
#include "oCGame.h"
#include "zCMaterial.h"
#include "zCModel.h"
#include "zCMorphMesh.h"
#include "zCTexture.h"
#include "zCVob.h"

extern bool FeatureLevel10Compatibility;
extern VS_ExConstantBuffer_Wind g_windBuffer;

namespace {
    constexpr UINT kCameraSlot = 0;
    constexpr UINT kInstanceSlot = 1;
    constexpr UINT kMaterialSlot = 12;
    constexpr uint32_t kNoBatch = UINT32_MAX;
    constexpr uint32_t kMinDynamicBytes = 32 * 1024;
    constexpr float kAlphaRef = 170.0f / 255.0f;
    constexpr int kMaxFailures = 5;
    constexpr DXGI_FORMAT kIndexFormat = sizeof( VERTEX_INDEX ) == sizeof( unsigned short ) ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;

    ID3D11Buffer* NativeBuffer( GfxVertexBuffer* buffer ) {
        return buffer ? D3D11VertexBuffer::From( buffer )->GetVertexBuffer().Get() : nullptr;
    }

    ID3D11ShaderResourceView* TextureView( zCTexture* texture ) {
        MyDirectDrawSurface7* surface = texture->GetSurface();
        if ( !surface || !surface->IsSurfaceReady() ) return nullptr;
        GfxTexture* native = surface->GetEngineTexture();
        return native ? static_cast<D3D11Texture*>( native )->GetShaderResourceView().Get() : nullptr;
    }

    zCTexture* CurrentTexture( zCMaterial* material ) {
        zCTexture* base = material->GetTextureSingle();
        if ( !base || !material->HasAnimatedTexture() ) return base;
        const zCTexAniCtrl* animation = material->GetTexAniCtrl();
        zCTexture* current = material->GetCurrentTexture();
        return current ? base->ReadyAniFrame( current, animation->GetChannel(), !animation->IsOneShot() ) : base;
    }

    uint32_t PushConstants( std::vector<uint8_t>& storage, const void* data, size_t size ) {
        const size_t offset = storage.size();
        storage.resize( offset + ( ( size + 255 ) & ~static_cast<size_t>( 255 ) ) );
        memcpy( storage.data() + offset, data, size );
        return static_cast<uint32_t>( offset );
    }

    void* Map( ID3D11DeviceContext1* context, ID3D11Buffer* buffer ) {
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        return SUCCEEDED( context->Map( buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped ) ) ? mapped.pData : nullptr;
    }

    bool Fill( ID3D11DeviceContext1* context, ID3D11Buffer* buffer, const void* data, size_t size ) {
        void* target = Map( context, buffer );
        if ( !target ) return false;
        memcpy( target, data, size );
        context->Unmap( buffer, 0 );
        return true;
    }

    class CommandWriter {
    public:
        CommandWriter( ID3D11DeviceContext1* context, ID3D11Buffer* constants )
            : m_Context( context ), m_Constants( constants ) {
            m_VertexOffsets.fill( UINT32_MAX );
        }

        void Vertex( ID3D11VertexShader* shader, ID3D11InputLayout* layout ) {
            if ( m_Layout != layout ) {
                m_Layout = layout;
                m_Context->IASetInputLayout( layout );
            }
            if ( m_VertexShader != shader ) {
                m_VertexShader = shader;
                m_Context->VSSetShader( shader, nullptr, 0 );
            }
        }

        void Pixel( ID3D11PixelShader* shader, ID3D11ShaderResourceView* texture ) {
            if ( m_PixelShader != shader ) {
                m_PixelShader = shader;
                m_Context->PSSetShader( shader, nullptr, 0 );
            }
            if ( texture && m_Texture != texture ) {
                m_Texture = texture;
                m_Context->PSSetShaderResources( 0, 1, &texture );
            }
        }

        void VertexConstants( UINT slot, uint32_t offset, size_t size ) {
            if ( m_VertexOffsets[slot] == offset ) return;
            m_VertexOffsets[slot] = offset;
            const UINT first = offset / 16;
            const UINT count = static_cast<UINT>( ( size + 255 ) & ~static_cast<size_t>( 255 ) ) / 16;
            m_Context->VSSetConstantBuffers1( slot, 1, &m_Constants, &first, &count );
        }

        void PixelConstants( UINT slot, uint32_t offset, size_t size ) {
            const UINT first = offset / 16;
            const UINT count = static_cast<UINT>( ( size + 255 ) & ~static_cast<size_t>( 255 ) ) / 16;
            m_Context->PSSetConstantBuffers1( slot, 1, &m_Constants, &first, &count );
        }

        void Geometry( ID3D11Buffer* vertices, UINT stride, ID3D11Buffer* indices, DXGI_FORMAT format ) {
            if ( m_Vertices != vertices || m_Stride != stride ) {
                m_Vertices = vertices;
                m_Stride = stride;
                const UINT offset = 0;
                m_Context->IASetVertexBuffers( 0, 1, &vertices, &stride, &offset );
            }
            if ( indices && m_Indices != indices ) {
                m_Indices = indices;
                m_Context->IASetIndexBuffer( indices, format, 0 );
            }
        }

    private:
        ID3D11DeviceContext1* m_Context;
        ID3D11Buffer* m_Constants;
        ID3D11VertexShader* m_VertexShader = nullptr;
        ID3D11PixelShader* m_PixelShader = nullptr;
        ID3D11InputLayout* m_Layout = nullptr;
        ID3D11ShaderResourceView* m_Texture = nullptr;
        ID3D11Buffer* m_Vertices = nullptr;
        ID3D11Buffer* m_Indices = nullptr;
        UINT m_Stride = 0;
        std::array<uint32_t, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> m_VertexOffsets;
    };
}

D3D11ShadowRecorder::D3D11ShadowRecorder() = default;
D3D11ShadowRecorder::~D3D11ShadowRecorder() = default;

bool D3D11ShadowRecorder::CreateStates( float slopeBias ) {
    if ( m_CullFront && m_SlopeBias == slopeBias ) return true;

    GothicRasterizerStateInfo raster;
    raster.SetDefault();
    raster.CullMode = GothicRasterizerStateInfo::CM_CULL_FRONT;
    raster.DepthClipEnable = true;
    raster.SlopeScaledDepthBias = slopeBias;
    m_CullFront = std::make_unique<D3D11RasterizerStateInfo>( raster );
    raster.CullMode = GothicRasterizerStateInfo::CM_CULL_NONE;
    m_CullNone = std::make_unique<D3D11RasterizerStateInfo>( raster );

    GothicDepthBufferStateInfo depth;
    depth.SetDefault();
    depth.DepthBufferCompareFunc = GothicDepthBufferStateInfo::ECompareFunc::CF_COMPARISON_LESS_EQUAL;
    m_Depth = std::make_unique<D3D11DepthBufferState>( depth );

    GothicBlendStateInfo blend;
    blend.SetDefault();
    blend.ColorWritesEnabled = false;
    m_Blend = std::make_unique<D3D11BlendStateInfo>( blend );

    m_SlopeBias = slopeBias;
    return m_CullFront->State && m_CullNone->State && m_Depth->State && m_Blend->State;
}

bool D3D11ShadowRecorder::PrepareShaders( D3D11GraphicsEngine& engine ) {
    D3D11ShaderManager& shaders = engine.GetShaderManager();
    auto stage = [&shaders]( VShaderID id, UINT fullStride, UINT shortStride ) {
        VertexStage result;
        const auto& shader = shaders.GetVShader( id );
        if ( !shader ) return result;
        result.Shader = shader->GetShader();
        result.Layout = shader->GetNoMotionLayout();
        result.InstanceStride = result.Layout ? shortStride : fullStride;
        if ( !result.Layout ) result.Layout = shader->GetInputLayout();
        return result;
    };

    Frame& f = m_Frame;
    f.WorldDepth = stage( VShaderID::VS_ExDepth, 0, 0 );
    f.WorldPacked = stage( VShaderID::VS_ExPacked, 0, 0 );
    f.Vob = stage( VShaderID::VS_ExInstancedObj, sizeof( VobInstanceInfo ), kVobInstanceStrideNoMotion );
    f.Skeletal = stage( VShaderID::VS_ExSkeletal, 0, 0 );
    f.Node = stage( VShaderID::VS_ExNodeInstanced, sizeof( NodeAttachmentInstanceData ), kNodeAttachmentStrideNoMotion );
    for ( const VertexStage* s : { &f.WorldDepth, &f.WorldPacked, &f.Vob, &f.Skeletal, &f.Node } )
        if ( !s->Shader || !s->Layout ) return false;

    const auto& vob = shaders.GetVShader( VShaderID::VS_ExInstancedObj );
    f.WindSlot = vob->GetInputIndex( "WindParams" );
    f.WindMetaSlot = vob->GetInputIndex( "WindMetaData" );

    const auto& skeletal = shaders.GetVShader( VShaderID::VS_ExSkeletal );
    f.BonesSlot = skeletal->GetInputIndex( "BoneTransforms" );
    f.PrevBonesSlot = skeletal->GetInputIndex( "PrevBoneTransforms" );
    f.BoneRangeSlot = skeletal->GetInputIndex( "BoneTransformRange" );

    const auto& alpha = shaders.GetPShader( PShaderID::PS_DiffuseAlphaTestShadows );
    if ( !alpha ) return false;
    f.AlphaTest = alpha->GetShader();
    f.AlphaGraphicsSlot = alpha->GetInputIndex( "FFPipelineConstantBuffer" );
    f.AlphaDistanceSlot = alpha->GetInputIndex( "DIST_Distance" );

    return f.AlphaTest && f.AlphaGraphicsSlot >= 0 && f.BonesSlot >= 0 && f.BoneRangeSlot >= 0;
}

bool D3D11ShadowRecorder::Prepare( D3D11GraphicsEngine& engine, const Request& request ) {
    ZoneScopedN( "ShadowRecorder::Prepare" );
    Discard();

    const auto& state = Engine::GAPI->GetRendererState();
    const auto& settings = state.RendererSettings;
    if ( FeatureLevel10Compatibility || settings.MaxNumFaces != 0 || settings.GroundSnow || settings.SnowGeometry || settings.ActorSnow
        || settings.ObjectMaterialWaves || !settings.EnableShadows || !settings.DrawShadowGeometry || !Engine::GAPI->GetSky()->IsMainLightUp()
        || !Engine::GAPI->GetVegetationBoxes().empty() ) return false;

    MeshInfo* world = Engine::GAPI->GetWrappedWorldMesh();
    if ( !world || !world->MeshVertexBuffer || !world->MeshIndexBuffer || !world->MeshShadowIndexBuffer ) return false;

    if ( !m_Device ) m_Device = engine.GetDevice();
    if ( !CreateStates( settings.DebugSettings.ShadowCascades.ShadowDepthSlopeBias ) || !PrepareShaders( engine ) ) return false;

    Frame& f = m_Frame;
    f.WindMetaSlot = settings.WindQuality > 0 || settings.HeroAffectsObjects ? f.WindMetaSlot : -1;
    if ( f.WindSlot >= 0 && f.WindMetaSlot < 0 && ( settings.WindQuality > 0 || settings.HeroAffectsObjects ) ) return false;

    f.NumCascades = request.NumCascades;
    for ( int i = 0; i < request.NumCascades; ++i ) {
        const CameraReplacement& camera = ( *request.Cameras )[i];
        if ( !request.Targets[i].View || !camera.frustum.IsValid() || m_Cascades[i].Failures > kMaxFailures ) return false;
        VS_ExConstantBuffer_PerFrame& constants = f.Cameras[i];
        constants.View = camera.ViewReplacement;
        constants.Projection = camera.ProjectionReplacement;
        XMStoreFloat4x4( &constants.ViewProj, XMMatrixMultiply(
            XMLoadFloat4x4( &camera.ProjectionReplacement ), XMLoadFloat4x4( &camera.ViewReplacement ) ) );
        constants.PrevViewProj = constants.UnjitteredViewProj = constants.ViewProj;
        f.Frustums[i] = camera.frustum;
        f.Targets[i] = request.Targets[i].View;
        f.Sizes[i] = request.Targets[i].Size;
        if ( !m_Cascades[i].Context && FAILED( m_Device->CreateDeferredContext1( 0, m_Cascades[i].Context.GetAddressOf() ) ) ) {
            Logging::Err( "ShadowRecorder: could not create a deferred context" );
            return false;
        }
    }

    for ( int i = request.NumCascades; i < MAX_CSM_CASCADES; ++i ) f.Targets[i].Reset();

    f.MovedVobs.clear();
    for ( VobInfo* vob : Engine::GAPI->GetDynamicallyAddedVobs() ) {
        vob->MovedSlot = static_cast<uint32_t>( f.MovedVobs.size() );
        f.MovedVobs.push_back( { vob, vob->WorldMatrix } );
    }

    f.Wind = g_windBuffer;
    const XMFLOAT3 player = Engine::GAPI->GetPlayerVob() ? Engine::GAPI->GetPlayerVob()->GetPositionWorld() : XMFLOAT3( 0, 0, 0 );
    f.Wind.playerPos = float3( player.x, player.y, player.z );
    f.Graphics = state.GraphicsState;
    f.Graphics.FF_AlphaRef = kAlphaRef;
    MaterialFx::GetWaveTimes( f.WaveNow, f.WavePrevious );

    const int lastCascade = std::max( settings.NumShadowCascades - 1, 0 );
    const int firstLod = settings.DebugSettings.ShadowCascades.FirstLodCascade;
    f.FirstLodCascade = firstLod < 0 ? std::max( lastCascade, 1 ) : firstLod;
    f.AttachmentCascades = settings.ShadowFrustumCullingMode == GothicRendererSettings::E_ShadowFrustumCulling::SHD_FRUSTUM_CULLING_AGGRESSIVE
        ? 2 : MAX_CSM_CASCADES;
    f.World = settings.DrawWorldMesh != 0;
    f.Vobs = settings.DrawVOBs;
    f.Waves = settings.WaterWaves != GothicRendererSettings::WATER_WAVES_OFF;
    f.WaveBorders = engine.m_WaveSourceSRV != nullptr;
    f.AnimateStatics = settings.AnimateStaticVobs;

    f.Sampler = engine.GetDefaultSamplerState();
    f.CullFront = m_CullFront->State;
    f.CullNone = m_CullNone->State;
    f.Depth = m_Depth->State;
    f.Blend = m_Blend->State;
    f.WorldPositions = NativeBuffer( world->MeshPositionBuffer.get() );
    f.WorldVertices = NativeBuffer( world->MeshVertexBuffer.get() );
    f.WorldIndices = NativeBuffer( world->MeshIndexBuffer.get() );
    f.WorldShadowIndices = NativeBuffer( world->MeshShadowIndexBuffer.get() );
    f.WaveTables = { engine.m_WaveSourceSRV, engine.m_WaveSourceSRV ? engine.m_WaveTableSRV : nullptr };

    f.Casters.clear();
    f.Parts.clear();
    f.Attachments.clear();
    f.Skeletals = false;
    if ( request.Skeletals && settings.DrawSkeletalMeshes ) PrepareSkeletals( engine, request );
    return true;
}

void D3D11ShadowRecorder::PrepareSkeletals( D3D11GraphicsEngine& engine, const Request& request ) {
    ZoneScopedN( "ShadowRecorder::PrepareSkeletals" );
    Frame& f = m_Frame;
    auto& settings = Engine::GAPI->GetRendererState().RendererSettings;
    const bool culling = settings.IsShadowFrustumCullingEnabled();
    const XMVECTOR position = XMLoadFloat3( &request.Position );
    const XMVECTOR radiusSq = XMVectorReplicate( settings.SkeletalMeshDrawRadius * settings.SkeletalMeshDrawRadius );
    const int skeletalCascades = settings.ShadowFrustumCullingMode == GothicRendererSettings::E_ShadowFrustumCulling::SHD_FRUSTUM_CULLING_DISABLED
        ? MAX_CSM_CASCADES : std::clamp( settings.NumShadowCascades, 1, 3 );
    D3D11SkeletalPoseCache& poses = engine.GetSkeletalPoseCache();

    for ( SkeletalVobInfo* vob : Engine::GAPI->GetSkeletalMeshVobs() ) {
        if ( !vob->VisualInfo ) continue;
        if ( vob->Vob->GetVisualAlpha() && vob->Vob->GetVobTransparency() < 0.7f ) continue;
        if ( XMVector3Greater( XMVector3LengthSq( vob->Vob->GetPositionWorldXM() - position ), radiusSq ) ) continue;

        const zTBBox3D box = vob->Vob->GetBBox();
        uint32_t mask = 0;
        for ( int i = 0; i < std::min( f.NumCascades, skeletalCascades ); ++i )
            if ( ( request.UpdatedCascades & ( 1u << i ) ) && ( !culling || f.Frustums[i].Intersects( box ) ) ) mask |= 1u << i;
        if ( !mask ) continue;

        zCModel* model = static_cast<zCModel*>( vob->Vob->GetVisual() );
        if ( !model ) continue;
        model->SetIsVisible( true );

        auto* visual = static_cast<SkeletalMeshVisualInfo*>( vob->VisualInfo );
        if ( !visual->GetIsReady() || !vob->Vob->GetShowVisual() ) continue;

        vob->UpdateState();
        const D3D11SkeletalPoseCache::Pose pose = poses.Acquire( vob, model );
        if ( pose.Count == 0 ) continue;

        SkeletalCaster caster = {};
        caster.CascadeMask = mask;
        const XMMATRIX world = SnowTracks::SkeletalWorld( vob, model );
        XMStoreFloat4x4( &caster.Instance.World, world );
        caster.Instance.PrevWorld = caster.Instance.World;
        caster.Instance.PI_ModelColor = float4( 1.0f, 1.0f, 1.0f, 1.0f );
        caster.Instance.PI_ModelFatness = model->GetModelFatness();
        caster.Bones = {};
        caster.Bones.BoneOffset = pose.Offset;
        caster.Bones.PrevBoneOffset = pose.Offset;
        caster.Bones.BoneCount = pose.Count;
        caster.Bones.UseStructuredBones = 1u;

        caster.FirstPart = static_cast<uint32_t>( f.Parts.size() );
        if ( !visual->SkeletalMeshes.empty() ) {
            if ( !model->GetDrawHandVisualsOnly() || *reinterpret_cast<BYTE*>( 0x57A694 ) == 0x90 ) {
                for ( auto const& [material, meshes] : visual->SkeletalMeshes ) {
                    if ( !material ) continue;
                    for ( auto const& mesh : meshes ) f.Parts.push_back( { mesh.get(), material } );
                }
            }
        } else if ( model->GetMeshSoftSkinList()->NumInArray > 0 ) {
            WorldConverter::ExtractSkeletalMeshFromVob( model, visual );
        }
        caster.PartCount = static_cast<uint32_t>( f.Parts.size() ) - caster.FirstPart;

        AddAttachments( vob, caster, poses.Bones( pose ), world );
        f.Casters.push_back( caster );
    }

    if ( !poses.Flush() ) {
        f.Casters.clear();
        return;
    }
    f.Bones = poses.GetBonesSRV();
    f.PrevBones = poses.GetPrevBonesSRV();
    f.Skeletals = true;
}

void D3D11ShadowRecorder::AddAttachments( SkeletalVobInfo* vob, SkeletalCaster& caster, std::span<const XMFLOAT4X4> bones, FXMMATRIX world ) {
    zCModel* model = static_cast<zCModel*>( vob->Vob->GetVisual() );
    const bool handsOnly = model->GetDrawHandVisualsOnly();
    zCModelNodeInst** nodes = model->GetNodeList()->Array;
    SkeletalNodeAttachments& attachments = *vob->NodeAttachments;

    caster.FirstAttachment = static_cast<uint32_t>( m_Frame.Attachments.size() );
    for ( uint32_t i = 0; i < bones.size(); ++i ) {
        zCModelNodeInst* node = nodes[i];
        if ( !node->NodeVisual ) continue;

        if ( handsOnly ) {
            const std::string_view name = node->ProtoNode->NodeName.ToView();
            if ( !name.contains( "HAND" ) && ( *reinterpret_cast<BYTE*>( 0x57A694 ) != 0x90 || !name.contains( "ARM" ) ) ) continue;
        }

        auto found = attachments.find( static_cast<int>( i ) );
        if ( found == attachments.end() ) {
            WorldConverter::ExtractNodeVisualAsync( static_cast<int>( i ), node, attachments );
            found = attachments.find( static_cast<int>( i ) );
        }
        if ( found != attachments.end() && !found->second.empty() && found->second[0]->GetIsReady()
            && node->NodeVisual != found->second[0]->Visual ) {
            WorldConverter::ExtractNodeVisualAsync( static_cast<int>( i ), node, attachments );
            found = attachments.find( static_cast<int>( i ) );
        }
        if ( found == attachments.end() || found->second.empty() ) continue;

        XMFLOAT4X4 nodeWorld;
        XMStoreFloat4x4( &nodeWorld, world * XMLoadFloat4x4( &bones[i] ) );
        for ( MeshVisualInfo* visual : found->second ) {
            if ( !visual->GetIsReady() || !visual->Visual ) continue;
            Attachment attachment;
            const bool morph = strcmp( visual->Visual->GetFileExtension( 0 ), ".MMS" ) == 0;
            attachment.Visual = morph && visual->RestVisual && visual->RestVisual->GetIsReady() ? visual->RestVisual : visual;
            PackAffine3x4( attachment.World, nodeWorld );
            m_Frame.Attachments.push_back( attachment );
        }
    }
    caster.AttachmentCount = static_cast<uint32_t>( m_Frame.Attachments.size() ) - caster.FirstAttachment;
}

void D3D11ShadowRecorder::Reset( Cascade& c, int index ) {
    const Frame& f = m_Frame;
    c.ConstantData.clear();
    c.Sections.clear();
    c.WorldOpaque.clear();
    c.SunBlockers.clear();
    c.WorldAlpha.clear();
    c.Visuals.clear();
    c.CasterBatches.clear();
    c.Cursors.clear();
    c.VobDraws.clear();
    c.SkeletalDraws.clear();
    c.AttachmentDraws.clear();
    c.Morphs.clear();
    c.VobInstances = 0;
    c.AttachmentBase = 0;
    c.Triangles = 0;
    c.DrawnVobs = 0;

    XMFLOAT4X4 identity[4];
    XMStoreFloat4x4( &identity[0], XMMatrixIdentity() );
    identity[1] = identity[0];
    memset( &identity[2], 0, sizeof( XMFLOAT4X4 ) * 2 );
    const D3D11GraphicsEngine::MaterialFxCB neutral = {};
    const float4 distance( FLT_MAX, 0, 0, 0 );
    c.CameraOffset = PushConstants( c.ConstantData, &f.Cameras[index], sizeof( f.Cameras[index] ) );
    c.IdentityOffset = PushConstants( c.ConstantData, identity, sizeof( identity ) );
    c.NeutralMaterialOffset = PushConstants( c.ConstantData, &neutral, sizeof( neutral ) );
    c.GraphicsOffset = PushConstants( c.ConstantData, &f.Graphics, sizeof( f.Graphics ) );
    c.DistanceOffset = PushConstants( c.ConstantData, &distance, sizeof( distance ) );
    c.WindOffset = PushConstants( c.ConstantData, &f.Wind, sizeof( f.Wind ) );
}

uint32_t D3D11ShadowRecorder::MaterialConstants( Cascade& c, zCMaterial* material, bool textured, bool object ) {
    const Frame& f = m_Frame;
    D3D11GraphicsEngine::MaterialFxCB constants = {};
    bool active = false;
    float2 offset;
    if ( textured && MaterialFx::GetOffset( material, offset ) ) {
        constants.TexAniOffset = XMFLOAT2( offset.x, offset.y );
        active = true;
    }
    float4 wave;
    if ( !object && MaterialFx::GetWave( material, wave ) ) {
        constants.Wave = XMFLOAT4( wave.x, wave.y, wave.z, wave.w );
        constants.WaveTimeMs = f.WaveNow;
        constants.WavePrevTimeMs = f.WavePrevious;
        active = true;
    } else if ( f.WaveBorders && f.Waves && MaterialFx::IsWaveBorder( material ) ) {
        constants.Wave.x = -1.0f;
        constants.WaveTimeMs = f.WaveNow;
        constants.WavePrevTimeMs = f.WavePrevious;
        active = true;
    }
    return active ? PushConstants( c.ConstantData, &constants, sizeof( constants ) ) : c.NeutralMaterialOffset;
}

void D3D11ShadowRecorder::GatherWorld( Cascade& c, int index ) {
    ZoneScopedN( "ShadowRecorder::GatherWorld" );
    const Frustum& frustum = m_Frame.Frustums[index];
    Engine::GAPI->CollectVisibleSections( c.Sections, &frustum, false );

    for ( const WorldMeshSectionInfo* section : c.Sections ) {
        for ( const auto& [key, mesh] : section->WorldMeshes ) {
            const auto type = key.Info->MaterialType;
            if ( type != MaterialInfo::MT_None && type != MaterialInfo::MT_SunBlocker ) continue;
            if ( !Engine::GAPI->IsWorldMeshVisibleInFrustum( mesh, frustum ) ) continue;

            zCMaterial* material = key.Material;
            const auto alphaFunc = material->GetAlphaFunc();
            if ( ( alphaFunc > zMAT_ALPHA_FUNC_NONE && alphaFunc != zMAT_ALPHA_FUNC_TEST )
                || ( alphaFunc == 0 && zColor( material->GetColor() ).bgra.alpha < 255 ) ) continue;

            if ( type == MaterialInfo::MT_SunBlocker ) {
                c.SunBlockers.push_back( { mesh->BaseIndexLocation, static_cast<uint32_t>( mesh->Indices.size() ) } );
                continue;
            }

            zCTexture* single = material->GetTextureSingle();
            if ( ( single && single->HasAlphaChannel() ) || MaterialFx::HasVertexMotion( material ) ) {
                zCTexture* texture = CurrentTexture( material );
                if ( !texture || texture->GetCacheState() != zRES_CACHED_IN ) continue;
                if ( ID3D11ShaderResourceView* view = TextureView( texture ) )
                    c.WorldAlpha.push_back( { view, mesh, MaterialConstants( c, material, true, false ) } );
            } else {
                c.WorldOpaque.push_back( { mesh->BaseShadowIndexLocation, ShadowCasting::ShadowAwareIndexCount( mesh, false ) } );
            }
        }
    }

    std::sort( c.WorldOpaque.begin(), c.WorldOpaque.end(), []( const IndexRange& a, const IndexRange& b ) { return a.First < b.First; } );
    size_t merged = 0;
    for ( size_t i = 0; i < c.WorldOpaque.size(); ++i ) {
        const IndexRange range = c.WorldOpaque[i];
        if ( range.Count == 0 ) continue;
        c.Triangles += range.Count / 3;
        if ( merged > 0 && c.WorldOpaque[merged - 1].First + c.WorldOpaque[merged - 1].Count == range.First ) {
            c.WorldOpaque[merged - 1].Count += range.Count;
        } else {
            c.WorldOpaque[merged++] = range;
        }
    }
    c.WorldOpaque.resize( merged );
    std::sort( c.WorldAlpha.begin(), c.WorldAlpha.end(), []( const WorldDraw& a, const WorldDraw& b ) { return a.Texture < b.Texture; } );
}

void D3D11ShadowRecorder::GatherVobs( Cascade& c, int index, const std::vector<VobInfo*>& casters ) {
    ZoneScopedN( "ShadowRecorder::GatherVobs" );
    c.CasterBatches.reserve( casters.size() );
    for ( const VobInfo* caster : casters ) {
        auto* visual = static_cast<MeshVisualInfo*>( caster->VisualInfo );
        if ( !visual || !visual->GetIsReady() ) {
            c.CasterBatches.push_back( kNoBatch );
            continue;
        }
        uint32_t& slot = visual->ShadowBatch[index];
        if ( slot >= c.Visuals.size() || c.Visuals[slot].Visual != visual ) {
            slot = static_cast<uint32_t>( c.Visuals.size() );
            c.Visuals.push_back( { visual, 0, 0 } );
        }
        ++c.Visuals[slot].Count;
        c.CasterBatches.push_back( slot );
    }

    for ( VisualBatch& batch : c.Visuals ) {
        batch.First = c.VobInstances;
        c.VobInstances += batch.Count;
        c.Cursors.push_back( batch.First );
    }

    for ( uint32_t b = 0; b < c.Visuals.size(); ++b ) {
        MeshVisualInfo* visual = c.Visuals[b].Visual;
        if ( m_Frame.AnimateStatics && visual->MorphMeshVisual
            && reinterpret_cast<zCMorphMesh*>( visual->MorphMeshVisual )->GetNumAniChannels() > 0 ) c.Morphs.push_back( visual );

        for ( const auto& [key, meshes] : visual->MeshesByTexture ) {
            if ( meshes.empty() ) continue;
            zCMaterial* material = key.Material;
            zCTexture* texture = material ? CurrentTexture( material ) : nullptr;
            if ( texture && texture->GetCacheState() != zRES_CACHED_IN ) continue;

            const bool tested = texture && ( texture->HasAlphaChannel() || material->GetAlphaFunc() != zRND_ALPHA_FUNC_NONE );
            ID3D11ShaderResourceView* view = tested ? TextureView( texture ) : nullptr;
            if ( tested && !view ) continue;
            const uint32_t constants = MaterialConstants( c, material, tested, false );
            for ( MeshInfo* mesh : meshes )
                c.VobDraws.push_back( { view, mesh, b, constants, tested && index < m_Frame.FirstLodCascade } );
        }
    }
    std::sort( c.VobDraws.begin(), c.VobDraws.end(), []( const VobDraw& a, const VobDraw& b ) {
        return a.Texture != b.Texture ? a.Texture < b.Texture : a.Batch < b.Batch;
    } );
}

void D3D11ShadowRecorder::GatherSkeletals( Cascade& c, int index ) {
    ZoneScopedN( "ShadowRecorder::GatherSkeletals" );
    const Frame& f = m_Frame;
    const uint32_t bit = 1u << index;
    for ( uint32_t s = 0; s < f.Casters.size(); ++s ) {
        const SkeletalCaster& caster = f.Casters[s];
        if ( !( caster.CascadeMask & bit ) ) continue;
        if ( caster.PartCount > 0 ) {
            const uint32_t instance = PushConstants( c.ConstantData, &caster.Instance, sizeof( caster.Instance ) );
            const uint32_t bones = PushConstants( c.ConstantData, &caster.Bones, sizeof( caster.Bones ) );
            c.SkeletalDraws.push_back( { s, instance, bones } );
        }
        if ( index >= f.AttachmentCascades ) continue;

        for ( uint32_t a = caster.FirstAttachment; a < caster.FirstAttachment + caster.AttachmentCount; ++a ) {
            for ( const auto& [material, meshes] : f.Attachments[a].Visual->Meshes ) {
                zCTexture* texture = material ? material->GetTextureSingle() : nullptr;
                if ( material && ( !texture || texture->GetNameView().starts_with( "HUM_TEETH_V0.TGA" ) ) ) continue;
                const bool tested = texture && ( texture->HasAlphaChannel() || material->HasAlphaTest() );
                ID3D11ShaderResourceView* view = nullptr;
                if ( tested ) {
                    zCTexture* current = CurrentTexture( material );
                    if ( !current || current->GetCacheState() != zRES_CACHED_IN ) current = texture;
                    if ( current->GetCacheState() == zRES_CACHED_IN ) view = TextureView( current );
                    if ( !view ) continue;
                }
                const uint32_t constants = MaterialConstants( c, material, tested, true );
                for ( auto const& mesh : meshes ) c.AttachmentDraws.push_back( { view, mesh.get(), material, a, constants } );
            }
        }
    }
    std::sort( c.AttachmentDraws.begin(), c.AttachmentDraws.end(), []( const AttachmentDraw& a, const AttachmentDraw& b ) {
        return a.Texture != b.Texture ? a.Texture < b.Texture : a.Mesh < b.Mesh;
    } );
}

bool D3D11ShadowRecorder::Reserve( DynamicBuffer& buffer, uint32_t bytes, UINT bindFlags, UINT structure ) {
    if ( buffer.Buffer && buffer.Size >= bytes ) return true;

    const uint32_t size = ( std::max( bytes + bytes / 2, kMinDynamicBytes ) + 255 ) & ~255u;
    D3D11_BUFFER_DESC desc = {};
    desc.ByteWidth = size;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = bindFlags;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    desc.MiscFlags = structure ? D3D11_RESOURCE_MISC_BUFFER_STRUCTURED : 0;
    desc.StructureByteStride = structure;
    buffer.View.Reset();
    buffer.Size = 0;
    if ( FAILED( m_Device->CreateBuffer( &desc, nullptr, buffer.Buffer.ReleaseAndGetAddressOf() ) ) ) return false;
    if ( structure ) {
        D3D11_SHADER_RESOURCE_VIEW_DESC view = {};
        view.Format = DXGI_FORMAT_UNKNOWN;
        view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        view.Buffer.NumElements = size / structure;
        if ( FAILED( m_Device->CreateShaderResourceView( buffer.Buffer.Get(), &view, buffer.View.GetAddressOf() ) ) ) return false;
    }
    buffer.Size = size;
    return true;
}

bool D3D11ShadowRecorder::Upload( Cascade& c, const std::vector<VobInfo*>& casters ) {
    ZoneScopedN( "ShadowRecorder::Upload" );
    const Frame& f = m_Frame;
    ID3D11DeviceContext1* context = c.Context.Get();

    if ( !Reserve( c.Constants, static_cast<uint32_t>( c.ConstantData.size() ), D3D11_BIND_CONSTANT_BUFFER, 0 )
        || !Fill( context, c.Constants.Buffer.Get(), c.ConstantData.data(), c.ConstantData.size() ) ) return false;

    const uint32_t vobBytes = c.VobInstances * f.Vob.InstanceStride;
    c.AttachmentBase = ( vobBytes + 255 ) & ~255u;
    const uint32_t bytes = c.AttachmentBase + static_cast<uint32_t>( c.AttachmentDraws.size() ) * f.Node.InstanceStride;
    if ( bytes == 0 ) return true;
    if ( !Reserve( c.Instances, bytes, D3D11_BIND_VERTEX_BUFFER, 0 ) ) return false;

    auto* target = static_cast<uint8_t*>( Map( context, c.Instances.Buffer.Get() ) );
    if ( !target ) return false;
    for ( size_t i = 0; i < c.CasterBatches.size(); ++i ) {
        const uint32_t batch = c.CasterBatches[i];
        if ( batch == kNoBatch ) continue;
        const VobInfo& caster = *casters[i];
        VobInstanceInfo instance = {};
        const bool moved = caster.MovedSlot < f.MovedVobs.size() && f.MovedVobs[caster.MovedSlot].Vob == &caster;
        PackAffine3x4( instance.world, moved ? f.MovedVobs[caster.MovedSlot].World : caster.WorldMatrix );
        ApplyWaterBob( instance, caster );
        instance.prevWorld = instance.world;
        instance.color = caster.GroundColor;
        const zTAnimationMode animation = caster.Vob->GetVisualAniMode();
        if ( animation != zVISUAL_ANIMODE_NONE ) {
            instance.canBeAffectedByPlayer = !caster.Vob->GetDynColl() ? 1.0f : 0.0f;
            GothicAPI::ProcessVobAnimation( caster.Vob, animation, instance );
        }
        instance.GP_Slot = batch & kGpSlotWindIndexMask;
        memcpy( target + c.Cursors[batch]++ * f.Vob.InstanceStride, &instance, f.Vob.InstanceStride );
    }
    uint8_t* nodes = target + c.AttachmentBase;
    for ( const AttachmentDraw& draw : c.AttachmentDraws ) {
        NodeAttachmentInstanceData instance;
        instance.World = f.Attachments[draw.Attachment].World;
        instance.ColorFlags = 0xFFFFFF;
        instance.PrevWorld = instance.World;
        memcpy( nodes, &instance, f.Node.InstanceStride );
        nodes += f.Node.InstanceStride;
    }
    context->Unmap( c.Instances.Buffer.Get(), 0 );

    if ( f.WindMetaSlot >= 0 && !c.Visuals.empty() ) {
        const uint32_t metaBytes = static_cast<uint32_t>( c.Visuals.size() * sizeof( VobWindMetadata ) );
        if ( !Reserve( c.WindMeta, metaBytes, D3D11_BIND_SHADER_RESOURCE, sizeof( VobWindMetadata ) ) ) return false;
        auto* meta = static_cast<VobWindMetadata*>( Map( context, c.WindMeta.Buffer.Get() ) );
        if ( !meta ) return false;
        for ( const VisualBatch& batch : c.Visuals ) {
            VobWindMetadata entry = {};
            entry.MinHeight = batch.Visual->BBox.Min.y;
            entry.MaxHeight = batch.Visual->BBox.Max.y;
            *meta++ = entry;
        }
        context->Unmap( c.WindMeta.Buffer.Get(), 0 );
    }
    return true;
}

void D3D11ShadowRecorder::Emit( Cascade& c, int index ) {
    ZoneScopedN( "ShadowRecorder::Emit" );
    const Frame& f = m_Frame;
    ID3D11DeviceContext1* context = c.Context.Get();

    D3D11_VIEWPORT viewport = {};
    viewport.Width = viewport.Height = static_cast<float>( f.Sizes[index] );
    viewport.MaxDepth = 1.0f;
    context->OMSetRenderTargets( 0, nullptr, f.Targets[index].Get() );
    context->RSSetViewports( 1, &viewport );
    context->ClearDepthStencilView( f.Targets[index].Get(), D3D11_CLEAR_DEPTH, 1.0f, 0 );
    context->RSSetState( f.CullFront.Get() );
    context->OMSetDepthStencilState( f.Depth.Get(), 0 );
    const FLOAT blendFactor[4] = {};
    context->OMSetBlendState( f.Blend.Get(), blendFactor, 0xFFFFFFFF );
    context->IASetPrimitiveTopology( D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST );
    context->PSSetSamplers( 0, 1, f.Sampler.GetAddressOf() );
    ID3D11ShaderResourceView* waves[2] = { f.WaveTables[0].Get(), f.WaveTables[1].Get() };
    context->VSSetShaderResources( D3D11GraphicsEngine::kWaveSourceSlot, 2, waves );

    CommandWriter commands( context, c.Constants.Buffer.Get() );
    const size_t materialSize = sizeof( D3D11GraphicsEngine::MaterialFxCB );
    commands.VertexConstants( kCameraSlot, c.CameraOffset, sizeof( VS_ExConstantBuffer_PerFrame ) );
    commands.VertexConstants( kInstanceSlot, c.IdentityOffset, sizeof( XMFLOAT4X4 ) * 4 );
    commands.VertexConstants( kMaterialSlot, c.NeutralMaterialOffset, materialSize );
    commands.PixelConstants( kMaterialSlot, c.NeutralMaterialOffset, materialSize );
    commands.PixelConstants( f.AlphaGraphicsSlot, c.GraphicsOffset, sizeof( f.Graphics ) );
    if ( f.AlphaDistanceSlot >= 0 ) commands.PixelConstants( f.AlphaDistanceSlot, c.DistanceOffset, sizeof( float4 ) );

    if ( !c.WorldOpaque.empty() ) {
        const VertexStage& stage = f.WorldPositions ? f.WorldDepth : f.WorldPacked;
        commands.Vertex( stage.Shader.Get(), stage.Layout.Get() );
        commands.Geometry( f.WorldPositions ? f.WorldPositions.Get() : f.WorldVertices.Get(),
            f.WorldPositions ? sizeof( float3 ) : sizeof( ExVertexStructGPU ), f.WorldShadowIndices.Get(), DXGI_FORMAT_R32_UINT );
        for ( const IndexRange& range : c.WorldOpaque ) context->DrawIndexed( range.Count, range.First, 0 );
    }

    if ( !c.SunBlockers.empty() || !c.WorldAlpha.empty() ) {
        commands.Vertex( f.WorldPacked.Shader.Get(), f.WorldPacked.Layout.Get() );
        commands.Geometry( f.WorldVertices.Get(), sizeof( ExVertexStructGPU ), f.WorldIndices.Get(), DXGI_FORMAT_R32_UINT );
    }
    if ( !c.SunBlockers.empty() ) {
        context->RSSetState( f.CullNone.Get() );
        for ( const IndexRange& range : c.SunBlockers ) {
            if ( range.Count ) context->DrawIndexed( range.Count, range.First, 0 );
            c.Triangles += range.Count / 3;
        }
        context->RSSetState( f.CullFront.Get() );
    }
    for ( const WorldDraw& draw : c.WorldAlpha ) {
        const UINT count = ShadowCasting::ShadowAwareIndexCount( draw.Mesh, true );
        if ( !count ) continue;
        commands.Pixel( f.AlphaTest.Get(), draw.Texture );
        commands.VertexConstants( kMaterialSlot, draw.MaterialOffset, materialSize );
        context->DrawIndexed( count, draw.Mesh->BaseIndexLocation, 0 );
        c.Triangles += count / 3;
    }

    if ( !c.VobDraws.empty() ) {
        commands.Vertex( f.Vob.Shader.Get(), f.Vob.Layout.Get() );
        if ( f.WindSlot >= 0 ) commands.VertexConstants( f.WindSlot, c.WindOffset, sizeof( f.Wind ) );
        if ( f.WindMetaSlot >= 0 ) context->VSSetShaderResources( f.WindMetaSlot, 1, c.WindMeta.View.GetAddressOf() );
        const UINT stride = f.Vob.InstanceStride;
        const UINT offset = 0;
        context->IASetVertexBuffers( 1, 1, c.Instances.Buffer.GetAddressOf(), &stride, &offset );
        for ( const VobDraw& draw : c.VobDraws ) {
            ID3D11Buffer* vertices = NativeBuffer( draw.Mesh->GetMeshVertexBuffer() );
            ID3D11Buffer* indices = NativeBuffer( ShadowCasting::ShadowAwareIndexBuffer( draw.Mesh, draw.FullIndices ) );
            const UINT count = ShadowCasting::ShadowAwareIndexCount( draw.Mesh, draw.FullIndices );
            if ( !vertices || !indices || !count ) continue;
            const VisualBatch& batch = c.Visuals[draw.Batch];
            commands.Pixel( draw.Texture ? f.AlphaTest.Get() : nullptr, draw.Texture );
            commands.VertexConstants( kMaterialSlot, draw.MaterialOffset, materialSize );
            commands.Geometry( vertices, sizeof( ExVertexStruct ), indices, kIndexFormat );
            context->DrawIndexedInstanced( count, batch.Count, 0, 0, batch.First );
            c.Triangles += count / 3 * batch.Count;
            ++c.DrawnVobs;
        }
    }

    commands.VertexConstants( kMaterialSlot, c.NeutralMaterialOffset, materialSize );
    if ( !c.SkeletalDraws.empty() ) {
        commands.Pixel( nullptr, nullptr );
        commands.Vertex( f.Skeletal.Shader.Get(), f.Skeletal.Layout.Get() );
        context->VSSetShaderResources( f.BonesSlot, 1, f.Bones.GetAddressOf() );
        if ( f.PrevBonesSlot >= 0 ) context->VSSetShaderResources( f.PrevBonesSlot, 1, f.PrevBones.GetAddressOf() );
        for ( const SkeletalDraw& draw : c.SkeletalDraws ) {
            const SkeletalCaster& caster = f.Casters[draw.Caster];
            commands.VertexConstants( kInstanceSlot, draw.InstanceOffset, sizeof( caster.Instance ) );
            commands.VertexConstants( f.BoneRangeSlot, draw.BonesOffset, sizeof( caster.Bones ) );
            for ( uint32_t p = caster.FirstPart; p < caster.FirstPart + caster.PartCount; ++p ) {
                const SkeletalPart& part = f.Parts[p];
                ID3D11Buffer* vertices = NativeBuffer( part.Mesh->MeshVertexBuffer.get() );
                ID3D11Buffer* indices = NativeBuffer( part.Mesh->MeshIndexBuffer.get() );
                const UINT count = static_cast<UINT>( part.Mesh->Indices.size() );
                if ( !vertices || !indices || !count ) continue;
                commands.Geometry( vertices, sizeof( ExSkelVertexStruct ), indices, kIndexFormat );
                context->DrawIndexed( count, 0, 0 );
                c.Triangles += count / 3;
            }
            ++c.DrawnVobs;
        }
    }

    if ( !c.AttachmentDraws.empty() ) {
        commands.Vertex( f.Node.Shader.Get(), f.Node.Layout.Get() );
        const UINT stride = f.Node.InstanceStride;
        const UINT offset = c.AttachmentBase;
        context->IASetVertexBuffers( 1, 1, c.Instances.Buffer.GetAddressOf(), &stride, &offset );
        for ( size_t first = 0; first < c.AttachmentDraws.size(); ) {
            const AttachmentDraw& draw = c.AttachmentDraws[first];
            size_t end = first + 1;
            while ( end < c.AttachmentDraws.size() && c.AttachmentDraws[end].Mesh == draw.Mesh
                && c.AttachmentDraws[end].Texture == draw.Texture ) ++end;
            const UINT instances = static_cast<UINT>( end - first );
            const UINT start = static_cast<UINT>( first );
            first = end;

            if ( draw.Material && Engine::GAPI->GetMaterialInfoFrom( draw.Material )->MaterialType == MaterialInfo::MT_FullAlpha ) continue;
            ID3D11Buffer* vertices = NativeBuffer( draw.Mesh->GetMeshVertexBuffer() );
            ID3D11Buffer* indices = NativeBuffer( draw.Mesh->GetMeshIndexBuffer() );
            if ( !vertices ) continue;
            commands.Pixel( draw.Texture ? f.AlphaTest.Get() : nullptr, draw.Texture );
            commands.VertexConstants( kMaterialSlot, draw.MaterialOffset, materialSize );
            commands.Geometry( vertices, sizeof( ExVertexStruct ), indices, kIndexFormat );
            if ( indices ) {
                const UINT count = static_cast<UINT>( draw.Mesh->Indices.size() );
                context->DrawIndexedInstanced( count, instances, 0, 0, start );
                c.Triangles += count / 3 * instances;
            } else {
                const UINT count = static_cast<UINT>( draw.Mesh->Vertices.size() );
                context->DrawInstanced( count, instances, 0, start );
                c.Triangles += count / 3 * instances;
            }
        }
    }
}

bool D3D11ShadowRecorder::RecordGuarded( D3D11ShadowRecorder* recorder, int index, const std::vector<VobInfo*>* casters ) {
    __try {
        recorder->RecordCascade( index, *casters );
        return true;
    } __except ( ExpFilter( GetExceptionInformation(), GetExceptionCode() ) ) {
        return false;
    }
}

void D3D11ShadowRecorder::Record( int index, const std::vector<VobInfo*>& casters ) {
    if ( RecordGuarded( this, index, &casters ) ) return;
    Cascade& c = m_Cascades[index];
    c.List.Reset();
    ++c.Failures;
    Logging::Err( "ShadowRecorder: cascade {} failed on its worker ({} so far), drawing it on the main thread", index, c.Failures );
}

void D3D11ShadowRecorder::RecordCascade( int index, const std::vector<VobInfo*>& casters ) {
    ZoneScopedN( "ShadowRecorder::Record" );
    Cascade& c = m_Cascades[index];
    if ( c.Open ) {
        Microsoft::WRL::ComPtr<ID3D11CommandList> unused;
        c.Context->FinishCommandList( FALSE, unused.GetAddressOf() );
    }
    c.Open = true;
    Reset( c, index );
    if ( m_Frame.World ) GatherWorld( c, index );
    if ( m_Frame.Vobs ) GatherVobs( c, index, casters );
    if ( m_Frame.Skeletals ) GatherSkeletals( c, index );
    if ( Upload( c, casters ) ) {
        Emit( c, index );
        ZoneScopedN( "ShadowRecorder::Finish" );
        c.Context->FinishCommandList( FALSE, c.List.ReleaseAndGetAddressOf() );
    } else {
        Microsoft::WRL::ComPtr<ID3D11CommandList> unused;
        c.Context->FinishCommandList( FALSE, unused.GetAddressOf() );
        c.List.Reset();
    }
    c.Open = false;
}

bool D3D11ShadowRecorder::Submit( int index, ID3D11DeviceContext1* context ) {
    ZoneScopedN( "ShadowRecorder::Submit" );
    Cascade& c = m_Cascades[index];
    if ( !c.List ) return false;
    for ( MeshVisualInfo* visual : c.Morphs ) WorldConverter::UpdateMorphMeshVisual( visual->MorphMeshVisual, visual );
    context->ExecuteCommandList( c.List.Get(), TRUE );
    c.List.Reset();
    auto& info = Engine::GAPI->GetRendererState().RendererInfo;
    info.FrameDrawnTriangles += c.Triangles;
    info.FrameDrawnVobs += c.DrawnVobs;
    return true;
}

void D3D11ShadowRecorder::Discard() {
    for ( Cascade& c : m_Cascades ) c.List.Reset();
}

void D3D11ShadowRecorder::Release() {
    Discard();
    m_Frame = Frame();
}
