#include "HookExceptionFilter.h"
#include <TlHelp32.h>
#include "StackWalker.h"
#include "LifetimeDebug.h"
#include <mutex>

namespace {
    class MyStackWalker : public StackWalker {
    public:
        void OnOutput( LPCSTR szText ) override {
            std::string_view text( szText );
            while ( !text.empty() && (text.back() == '\n' || text.back() == '\r') ) text.remove_suffix( 1 );
            Logging::Inf( "STACK: {}", text );
            StackWalker::OnOutput( szText );
        }

        static MyStackWalker& GetSingleton() { static MyStackWalker singleton; return singleton; }
    };
}

LONG WINAPI ExpFilter( EXCEPTION_POINTERS* pExp, DWORD dwExpCode ) {
    // Loud: a swallowed fault can leave engine or renderer state half updated, and whatever crashes later
    // (often far away from here) is a consequence of this one.
    static std::atomic<int> s_Count{ 0 };
    const int n = ++s_Count;
    Logging::Err( "Hook fault #{}: exception {:08x} at {}{}", n, static_cast<unsigned>( dwExpCode ),
        static_cast<const void*>( pExp->ExceptionRecord ? pExp->ExceptionRecord->ExceptionAddress : nullptr ),
        LifetimeDebug::FailFast() ? " - -GFAILFAST: passing it on to the crash handler" : " - swallowed, state may now be inconsistent" );
    static std::mutex s_Walk;
    {
        std::scoped_lock lock( s_Walk );
        MyStackWalker::GetSingleton().ShowCallstack( GetCurrentThread(), pExp->ContextRecord );
        Logging::Flush();
    }
    return LifetimeDebug::FailFast() ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_EXECUTE_HANDLER;
}

void InitCrashStackWalker() {
    MyStackWalker::GetSingleton();
}
