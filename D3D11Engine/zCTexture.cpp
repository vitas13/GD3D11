#include "pch.h"
#include "zCTexture.h"
#include "TextureStreamer.h"

namespace {
    // Main thread: queue the texture's load (the streamer on D3D12/Vulkan, ZenGin's resource manager otherwise)
    void RequestAniFrame( zCTexture* tex ) {
        TextureStreamer::Resident resident;
        if ( TextureStreamer::Request( tex, resident ) == TextureStreamer::Result::NotStreamed ) tex->CacheIn( 0.6f );
    }

    constexpr int kMinIndexedAniFrame = 16;

    struct AniFrameIndex {
        std::atomic<const zCTexture*> First{ nullptr };
        int Channel = 0;
        std::vector<zCTexture*> Frames;
    };
    std::array<AniFrameIndex, 16> g_AniFrameIndices;

    zCTexture* WalkAniFrames( zCTexture* tex, int channel, int steps ) {
        for ( int i = 0; i < steps; ++i ) {
            zCTexture* const next = tex->GetNextAni()[channel];
            if ( !next ) break;
            tex = next;
        }
        return tex;
    }

    AniFrameIndex* FindAniFrameIndex( zCTexture* first, int channel ) {
        AniFrameIndex* unused = nullptr;
        for ( AniFrameIndex& index : g_AniFrameIndices ) {
            const zCTexture* const owner = index.First.load( std::memory_order_acquire );
            if ( owner == first && index.Channel == channel ) return &index;
            if ( !owner && !unused ) unused = &index;
        }
        if ( unused ) {
            unused->Channel = channel;
            unused->Frames.assign( 1, first );
            unused->First.store( first, std::memory_order_release );
        }
        return unused;
    }

    zCTexture* AniFrameAt( zCTexture* first, int channel, int frame ) {
        if ( frame < kMinIndexedAniFrame || GetCurrentThreadId() != Engine::GAPI->GetMainThreadID() ) return WalkAniFrames( first, channel, frame );
        AniFrameIndex* const index = FindAniFrameIndex( first, channel );
        if ( !index ) return WalkAniFrames( first, channel, frame );

        const size_t wanted = static_cast<size_t>( frame );
        std::vector<zCTexture*>& frames = index->Frames;
        if ( wanted >= frames.size() ) {
            ZoneScopedN( "zCTexture::IndexAniFrames" );
            while ( wanted >= frames.size() ) {
                zCTexture* const next = frames.back()->GetNextAni()[channel];
                if ( !next ) break;
                frames.push_back( next );
            }
        }
        return frames[std::min( wanted, frames.size() - 1 )];
    }
}

void __fastcall zCTexture::Hooked_Destructor( zCTexture* thisptr ) {
    for ( AniFrameIndex& index : g_AniFrameIndices )
        if ( index.First.load( std::memory_order_acquire ) == thisptr ) index.First.store( nullptr, std::memory_order_release );
#if defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER)
    HookedFunctions::OriginalFunctions.original_zCTextureDestructor( thisptr );
#endif
}

zCTexture* zCTexture::GetIndexedAniTexture() {
    const int* numAniFrames = GetNumAniFrames();
    const int* actAniFrame = GetActAniFrame();
    zCTexture* tex = this;
    for ( int i = 0; i < zTEX_MAX_ANIS; ++i )
        if ( numAniFrames[i] != 0 ) tex = AniFrameAt( tex, i, actAniFrame[i] );

    if ( Proby::V[6] != 2 ) return tex;
    zCTexture* const walked = GetAniTexture();
    static int wrongFrames = 0;
    if ( walked != tex && ++wrongFrames <= 20 )
        Logging::Err( "Frame index of {}: frame {} is not the one the chain walk finds", GetNameView(), actAniFrame[0] );
    return walked;
}

bool zCTexture::IsReadyForDraw() {
    TextureStreamer::Resident resident;
    const TextureStreamer::Result streamed = TextureStreamer::Peek( this, resident );
    if ( streamed != TextureStreamer::Result::NotStreamed ) return streamed == TextureStreamer::Result::Ready;
    if ( GetCacheState() != zRES_CACHED_IN ) return false;
    MyDirectDrawSurface7* surface = GetSurface();
    return surface && surface->IsSurfaceReady();
}

zCTexture* zCTexture::ReadyAniFrame( zCTexture* current, int channel, bool looping ) {
    const int* numAniFrames = GetNumAniFrames();
    if ( channel < 0 || channel >= zTEX_MAX_ANIS || numAniFrames[channel] <= 1 ) return current;

    const bool mainThread = GetCurrentThreadId() == Engine::GAPI->GetMainThreadID();
    int frames[zTEX_MAX_ANIS];
    std::copy_n( GetActAniFrame(), zTEX_MAX_ANIS, frames );
    const int count = numAniFrames[channel];
    const int act = std::clamp( frames[channel], 0, count - 1 );

    if ( current->IsReadyForDraw() ) {
        if ( mainThread ) {
            frames[channel] = looping ? ( act + 1 ) % count : std::min( act + 1, count - 1 );
            if ( zCTexture* next = GetAniFrame( frames ); next && next != current ) RequestAniFrame( next );
        }
        return current;
    }

    if ( mainThread ) RequestAniFrame( current );
    // A one-shot (spell decal, trail) never steps back past its first frame into its end
    const int steps = looping ? count : act + 1;
    for ( int k = 1; k < steps; ++k ) {
        frames[channel] = ( act - k + count ) % count;
        zCTexture* frame = GetAniFrame( frames );
        if ( frame && frame != current && frame->IsReadyForDraw() ) return frame;
    }
    return current;
}
