#pragma once

#include <atomic>
#include <intrin.h>
#include <string>

namespace Strefy {
    struct Node {
        const void* Key = nullptr;
        const char* Name = nullptr;
        Node* Parent = nullptr;
        Node* Child = nullptr;
        Node* Next = nullptr;
        unsigned long long Ticks = 0;
        unsigned long long SeenTicks = 0;
        unsigned Calls = 0;
        unsigned SeenCalls = 0;
    };

    struct Thread {
        unsigned long Id = 0;
        Node Root;
        Node* Current = nullptr;
        Thread* Next = nullptr;
    };

    extern std::atomic<bool> On;
    extern constinit thread_local Thread* Tls;
    extern std::atomic<unsigned> ScriptSampleAsked;

    Thread* Register();
    Node* AddChild( Node* parent, const void* key, const char* name );
    void RenameCurrent( const char* name );
    void Frame();
    void KeepScriptSample( unsigned long long asked, int external, const int* positions, int depth );
    std::string Command( const std::string& arg, const std::string& dir );

    __forceinline Thread* Enter( const void* key, const char* name ) {
        Thread* thread = Tls;
        if ( !thread ) thread = Register();
        Node* node = thread->Current->Child;
        while ( node && node->Key != key ) node = node->Next;
        if ( !node ) node = AddChild( thread->Current, key, name );
        thread->Current = node;
        return thread;
    }

    __forceinline void Leave( Thread* thread, unsigned long long start ) {
        Node* node = thread->Current;
        node->Ticks += __rdtsc() - start;
        ++node->Calls;
        thread->Current = node->Parent;
    }

    class Scope {
    public:
        __forceinline Scope( const void* key, const char* name ) {
            if ( !On.load( std::memory_order_relaxed ) ) return;
            m_Thread = Enter( key, name );
            m_Start = __rdtsc();
        }
        __forceinline ~Scope() {
            if ( m_Thread ) Leave( m_Thread, m_Start );
        }
        Scope( const Scope& ) = delete;
        Scope& operator=( const Scope& ) = delete;

    private:
        Thread* m_Thread = nullptr;
        unsigned long long m_Start = 0;
    };
}

namespace Proby {
    constexpr int Count = 64;
    extern int V[Count];
    void Load();
    std::string Command( const std::string& arg );
}

#define STREFA_CAT2( a, b ) a##b
#define STREFA_CAT( a, b ) STREFA_CAT2( a, b )
#define STREFA( name ) static char STREFA_CAT( s_strefa, __LINE__ ); Strefy::Scope STREFA_CAT( strefa, __LINE__ )( &STREFA_CAT( s_strefa, __LINE__ ), name );

#undef ZoneScoped
#undef ZoneScopedN
#undef ZoneName
#undef FrameMark
#define ZoneScoped STREFA( __FUNCTION__ )
#define ZoneScopedN( name ) STREFA( name )
#define ZoneName( text, size ) if ( Strefy::On.load( std::memory_order_relaxed ) ) Strefy::RenameCurrent( text )
#define FrameMark Strefy::Frame()
