#pragma once

#include "pch.h"
#include <array>
#include <d3d11_1.h>
#include <memory>
#include <vector>
#include <wrl/client.h>

#include "ConstantBufferStructs.h"
#include "Frustum.h"
#include "GothicAPI.h"
#include "GothicGraphicsState.h"

class D3D11BlendStateInfo;
class D3D11DepthBufferState;
class D3D11GraphicsEngine;
class D3D11RasterizerStateInfo;
class D3D11VShader;
class zCMaterial;
struct MeshInfo;
struct MeshVisualInfo;
struct SkeletalMeshInfo;
struct SkeletalVobInfo;
struct VobInfo;
struct WorldMeshInfo;
struct WorldMeshSectionInfo;

class D3D11ShadowRecorder {
public:
    struct Target {
        ID3D11DepthStencilView* View = nullptr;
        UINT Size = 0;
    };

    struct Request {
        const std::array<CameraReplacement, MAX_CSM_CASCADES>* Cameras = nullptr;
        std::array<Target, MAX_CSM_CASCADES> Targets = {};
        int NumCascades = 0;
        uint32_t UpdatedCascades = 0;
        XMFLOAT3 Position = {};
        bool Skeletals = false;
    };

    D3D11ShadowRecorder();
    ~D3D11ShadowRecorder();

    bool Prepare( D3D11GraphicsEngine& engine, const Request& request );
    void Record( int cascade, const std::vector<VobInfo*>& casters );
    bool Submit( int cascade, ID3D11DeviceContext1* context );
    void Discard();
    void Release();
    bool HoldsResources() const { return m_Frame.WorldVertices != nullptr; }

    bool HoldsSkeletals() const { return m_Frame.Skeletals; }
    bool HasAnimatedCasters( int cascade ) const { return !m_Cascades[cascade].Morphs.empty(); }

private:
    struct DynamicBuffer {
        Microsoft::WRL::ComPtr<ID3D11Buffer> Buffer;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> View;
        uint32_t Size = 0;
    };

    struct VertexStage {
        Microsoft::WRL::ComPtr<ID3D11VertexShader> Shader;
        Microsoft::WRL::ComPtr<ID3D11InputLayout> Layout;
        UINT InstanceStride = 0;
    };

    struct IndexRange {
        uint32_t First;
        uint32_t Count;
    };

    struct WorldDraw {
        ID3D11ShaderResourceView* Texture;
        const WorldMeshInfo* Mesh;
        uint32_t MaterialOffset;
    };

    struct VisualBatch {
        MeshVisualInfo* Visual;
        uint32_t First;
        uint32_t Count;
    };

    struct VobDraw {
        ID3D11ShaderResourceView* Texture;
        MeshInfo* Mesh;
        uint32_t Batch;
        uint32_t MaterialOffset;
        bool FullIndices;
    };

    struct SkeletalPart {
        SkeletalMeshInfo* Mesh;
        zCMaterial* Material;
    };

    struct Attachment {
        MeshVisualInfo* Visual;
        Affine3x4 World;
    };

    struct SkeletalCaster {
        uint32_t CascadeMask;
        uint32_t FirstPart;
        uint32_t PartCount;
        uint32_t FirstAttachment;
        uint32_t AttachmentCount;
        VS_ExConstantBuffer_PerInstanceSkeletal Instance;
        VS_ExConstantBuffer_SkeletalBoneRange Bones;
    };

    struct AttachmentDraw {
        ID3D11ShaderResourceView* Texture;
        MeshInfo* Mesh;
        zCMaterial* Material;
        uint32_t Attachment;
        uint32_t MaterialOffset;
    };

    struct SkeletalDraw {
        uint32_t Caster;
        uint32_t InstanceOffset;
        uint32_t BonesOffset;
    };

    struct MovedVob {
        const VobInfo* Vob;
        XMFLOAT4X4 World;
    };

    struct Frame {
        std::array<VS_ExConstantBuffer_PerFrame, MAX_CSM_CASCADES> Cameras = {};
        std::array<Frustum, MAX_CSM_CASCADES> Frustums;
        std::array<Microsoft::WRL::ComPtr<ID3D11DepthStencilView>, MAX_CSM_CASCADES> Targets;
        std::array<UINT, MAX_CSM_CASCADES> Sizes = {};
        VS_ExConstantBuffer_Wind Wind = {};
        GothicGraphicsState Graphics = {};
        float WaveNow = 0.0f;
        float WavePrevious = 0.0f;
        int NumCascades = 0;
        int FirstLodCascade = 0;
        int AttachmentCascades = 0;
        int WindSlot = -1;
        int WindMetaSlot = -1;
        int AlphaGraphicsSlot = -1;
        int AlphaDistanceSlot = -1;
        int BonesSlot = -1;
        int PrevBonesSlot = -1;
        int BoneRangeSlot = -1;
        bool World = false;
        bool Vobs = false;
        bool Skeletals = false;
        bool Waves = false;
        bool WaveBorders = false;
        bool AnimateStatics = false;

        VertexStage WorldDepth;
        VertexStage WorldPacked;
        VertexStage Vob;
        VertexStage Skeletal;
        VertexStage Node;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> AlphaTest;
        Microsoft::WRL::ComPtr<ID3D11SamplerState> Sampler;
        Microsoft::WRL::ComPtr<ID3D11RasterizerState> CullFront;
        Microsoft::WRL::ComPtr<ID3D11RasterizerState> CullNone;
        Microsoft::WRL::ComPtr<ID3D11DepthStencilState> Depth;
        Microsoft::WRL::ComPtr<ID3D11BlendState> Blend;
        Microsoft::WRL::ComPtr<ID3D11Buffer> WorldPositions;
        Microsoft::WRL::ComPtr<ID3D11Buffer> WorldVertices;
        Microsoft::WRL::ComPtr<ID3D11Buffer> WorldIndices;
        Microsoft::WRL::ComPtr<ID3D11Buffer> WorldShadowIndices;
        std::array<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>, 2> WaveTables;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> Bones;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> PrevBones;

        std::vector<SkeletalCaster> Casters;
        std::vector<SkeletalPart> Parts;
        std::vector<Attachment> Attachments;
        std::vector<MovedVob> MovedVobs;
    };

    struct Cascade {
        Microsoft::WRL::ComPtr<ID3D11DeviceContext1> Context;
        Microsoft::WRL::ComPtr<ID3D11CommandList> List;
        DynamicBuffer Constants;
        DynamicBuffer Instances;
        DynamicBuffer WindMeta;

        std::vector<uint8_t> ConstantData;
        std::vector<WorldMeshSectionInfo*> Sections;
        std::vector<IndexRange> WorldOpaque;
        std::vector<IndexRange> SunBlockers;
        std::vector<WorldDraw> WorldAlpha;
        std::vector<VisualBatch> Visuals;
        std::vector<uint32_t> CasterBatches;
        std::vector<uint32_t> Cursors;
        std::vector<VobDraw> VobDraws;
        std::vector<SkeletalDraw> SkeletalDraws;
        std::vector<AttachmentDraw> AttachmentDraws;
        std::vector<MeshVisualInfo*> Morphs;

        uint32_t CameraOffset = 0;
        uint32_t IdentityOffset = 0;
        uint32_t NeutralMaterialOffset = 0;
        uint32_t GraphicsOffset = 0;
        uint32_t DistanceOffset = 0;
        uint32_t WindOffset = 0;
        uint32_t VobInstances = 0;
        uint32_t AttachmentBase = 0;
        uint32_t Triangles = 0;
        uint32_t DrawnVobs = 0;
        bool Open = false;
        int Failures = 0;
    };

    bool CreateStates( float slopeBias );
    bool PrepareShaders( D3D11GraphicsEngine& engine );
    void PrepareSkeletals( D3D11GraphicsEngine& engine, const Request& request );
    void AddAttachments( SkeletalVobInfo* vob, SkeletalCaster& caster, std::span<const XMFLOAT4X4> bones, FXMMATRIX world );

    void RecordCascade( int index, const std::vector<VobInfo*>& casters );
    static bool RecordGuarded( D3D11ShadowRecorder* recorder, int index, const std::vector<VobInfo*>* casters );
    void Reset( Cascade& cascade, int index );
    void GatherWorld( Cascade& cascade, int index );
    void GatherVobs( Cascade& cascade, int index, const std::vector<VobInfo*>& casters );
    void GatherSkeletals( Cascade& cascade, int index );
    bool Upload( Cascade& cascade, const std::vector<VobInfo*>& casters );
    void Emit( Cascade& cascade, int index );
    uint32_t MaterialConstants( Cascade& cascade, zCMaterial* material, bool textured, bool object );
    bool Reserve( DynamicBuffer& buffer, uint32_t bytes, UINT bindFlags, UINT structure );

    Microsoft::WRL::ComPtr<ID3D11Device1> m_Device;
    std::unique_ptr<D3D11RasterizerStateInfo> m_CullFront;
    std::unique_ptr<D3D11RasterizerStateInfo> m_CullNone;
    std::unique_ptr<D3D11DepthBufferState> m_Depth;
    std::unique_ptr<D3D11BlendStateInfo> m_Blend;
    float m_SlopeBias = 0.0f;

    Frame m_Frame;
    std::array<Cascade, MAX_CSM_CASCADES> m_Cascades;
};
