namespace ScriptSteps {
    enum Step : unsigned char {
        Add = 0, Subtract = 1, Multiply = 2, Divide = 3, Remainder = 4, BitOr = 5, BitAnd = 6, Less = 7, Greater = 8,
        Assign = 9, Or = 11, And = 12, ShiftLeft = 13, ShiftRight = 14, LessOrEqual = 15, Equal = 16, NotEqual = 17,
        GreaterOrEqual = 18, AssignAdd = 19, AssignSubtract = 20, AssignMultiply = 21, AssignDivide = 22, Plus = 30,
        Minus = 31, Not = 32, Complement = 33, Call = 61, CallExternal = 62, PushInt = 64, PushVariable = 65,
        PushInstance = 67, AssignPointer = 71, AssignFunction = 72, AssignInstance = 74, Jump = 75, JumpIfFalse = 76, SetInstance = 80, PushElement = 245
    };

    enum Type : unsigned { Float = 1, Int = 2, String = 3, Function = 5, Prototype = 6, Instance = 7 };

    constexpr int kValue = 0x40;
    constexpr int kVariable = 0x41;
    constexpr int kDataSize = 2048;
    constexpr int kStringSize = 20;
    constexpr unsigned kClassVariable = 0x40000;
    constexpr unsigned kExternal = 0x80000;
    constexpr unsigned kElementMask = 0xFFF;
    constexpr unsigned kCurrentInstance = 0x00AB6430;
    constexpr unsigned kCurrentInstanceAddress = 0x00AB6434;

    struct Symbol {
        unsigned char Name[20];
        Symbol* Next;
        int Content;
        int Offset;
        unsigned Flags;
    };

    struct Parser {
        unsigned char Unused0[0x18];
        Symbol** Symbols;
        int Unused1;
        int SymbolCount;
        unsigned char Unused2[0x24];
        const unsigned char* Code;
        const unsigned char* Position;
        unsigned char Unused3[8];
        int Data[kDataSize];
        int DataCount;
    };

    static_assert( sizeof( void* ) == 4 );
    static_assert( offsetof( Symbol, Content ) == 0x18 && offsetof( Symbol, Flags ) == 0x20 );
    static_assert( offsetof( Parser, Symbols ) == 0x18 && offsetof( Parser, SymbolCount ) == 0x20 );
    static_assert( offsetof( Parser, Code ) == 0x48 && offsetof( Parser, Position ) == 0x4C );
    static_assert( offsetof( Parser, Data ) == 0x58 && offsetof( Parser, DataCount ) == 0x2058 );

    bool RunKnownFunction( Parser* parser, int target );

    __forceinline int& IntAt( int address ) { return *reinterpret_cast<int*>( address ); }

    __forceinline int Argument( const unsigned char* step ) { return *reinterpret_cast<const int*>( step + 1 ); }

    __forceinline bool IsOperand( int type ) { return ( type & ~1 ) == kValue; }

    __forceinline Symbol* SymbolAt( const Parser* parser, int index ) {
        return index >= 0 && index < parser->SymbolCount ? parser->Symbols[index] : nullptr;
    }

    __forceinline bool Locate( Symbol* symbol, int element, int& address ) {
        if ( !symbol ) return false;
        const unsigned flags = symbol->Flags;
        const unsigned type = flags >> 12 & 0xF;
        if ( flags & kClassVariable ) {
            const int instance = IntAt( kCurrentInstanceAddress );
            if ( !instance ) return false;
            address = symbol->Offset + element * ( type == String ? kStringSize : 4 ) + instance;
            return true;
        }
        switch ( type ) {
        case Float:
        case Int:
            address = ( flags & kElementMask ) <= 1 ? reinterpret_cast<int>( &symbol->Content ) : symbol->Content + element * 4;
            return true;
        case String:
            address = symbol->Content + element * kStringSize;
            return true;
        case Function:
        case Prototype:
        case Instance:
            address = reinterpret_cast<int>( &symbol->Content );
            return true;
        default:
            address = symbol->Content;
            return true;
        }
    }

    __forceinline int PopOperand( Parser* parser ) {
        const int type = parser->Data[--parser->DataCount];
        const int value = parser->Data[--parser->DataCount];
        return type == kVariable ? IntAt( value ) : value;
    }

    __forceinline void Push( Parser* parser, int value, int type ) {
        const int count = parser->DataCount;
        parser->Data[count] = value;
        parser->Data[count + 1] = type;
        parser->DataCount = count + 2;
    }

    __forceinline bool HoldsOperand( const Parser* parser ) {
        const int count = parser->DataCount;
        return count >= 2 && count <= kDataSize && IsOperand( parser->Data[count - 1] );
    }

    __forceinline bool HoldsOperands( const Parser* parser ) {
        const int count = parser->DataCount;
        return count >= 4 && count <= kDataSize && IsOperand( parser->Data[count - 1] ) && IsOperand( parser->Data[count - 3] );
    }

    __forceinline bool HoldsTarget( const Parser* parser ) {
        const int count = parser->DataCount;
        return count >= 4 && count <= kDataSize && parser->Data[count - 1] == kVariable;
    }

    __forceinline bool HoldsDivision( const Parser* parser ) {
        if ( !HoldsOperands( parser ) ) return false;
        const int* top = parser->Data + parser->DataCount;
        const int left = top[-1] == kVariable ? IntAt( top[-2] ) : top[-2];
        const int right = top[-3] == kVariable ? IntAt( top[-4] ) : top[-4];
        return right != 0 && !( right == -1 && left == static_cast<int>( 0x80000000u ) );
    }

    __forceinline unsigned Bits( int value ) { return static_cast<unsigned>( value ); }

    __forceinline int Compute( unsigned char step, int left, int right ) {
        switch ( step ) {
        case Add: return static_cast<int>( Bits( left ) + Bits( right ) );
        case Subtract: return static_cast<int>( Bits( left ) - Bits( right ) );
        case Multiply: return static_cast<int>( Bits( left ) * Bits( right ) );
        case Divide: return left / right;
        case Remainder: return left % right;
        case BitOr: return left | right;
        case BitAnd: return left & right;
        case Less: return left < right;
        case Greater: return left > right;
        case Or: return left || right;
        case And: return left && right;
        case ShiftLeft: return static_cast<int>( Bits( left ) << ( right & 31 ) );
        case ShiftRight: return left >> ( right & 31 );
        case LessOrEqual: return left <= right;
        case Equal: return left == right;
        case NotEqual: return left != right;
        default: return left >= right;
        }
    }

#define SCRIPT_STEP_BINARY( STEP, READY )                                        \
        case STEP: {                                                             \
            if ( !READY( parser ) ) return;                                      \
            parser->Position = step + 1;                                         \
            const int left = PopOperand( parser );                               \
            const int right = PopOperand( parser );                              \
            Push( parser, Compute( STEP, left, right ), kValue );                \
            break;                                                               \
        }

    void __fastcall Run( Parser* parser ) {
        for ( ;; ) {
            const unsigned char* step = parser->Position;
            switch ( *step ) {
            case PushInt:
                if ( parser->DataCount < 0 || parser->DataCount > kDataSize - 2 ) return;
                parser->Position = step + 5;
                Push( parser, Argument( step ), kValue );
                break;
            case PushVariable: {
                int address;
                if ( parser->DataCount < 0 || parser->DataCount > kDataSize - 2 ) return;
                if ( !Locate( SymbolAt( parser, Argument( step ) ), 0, address ) ) return;
                parser->Position = step + 5;
                Push( parser, address, kVariable );
                break;
            }
            case PushElement: {
                int address;
                if ( parser->DataCount < 0 || parser->DataCount > kDataSize - 2 ) return;
                if ( !Locate( SymbolAt( parser, Argument( step ) ), step[5], address ) ) return;
                parser->Position = step + 6;
                Push( parser, address, kVariable );
                break;
            }
            case PushInstance: {
                const int count = parser->DataCount;
                if ( count < 0 || count > kDataSize - 1 ) return;
                parser->Position = step + 5;
                parser->Data[count] = Argument( step );
                parser->DataCount = count + 1;
                break;
            }
            SCRIPT_STEP_BINARY( Add, HoldsOperands )
            SCRIPT_STEP_BINARY( Subtract, HoldsOperands )
            SCRIPT_STEP_BINARY( Multiply, HoldsOperands )
            SCRIPT_STEP_BINARY( Divide, HoldsDivision )
            SCRIPT_STEP_BINARY( Remainder, HoldsDivision )
            SCRIPT_STEP_BINARY( BitOr, HoldsOperands )
            SCRIPT_STEP_BINARY( BitAnd, HoldsOperands )
            SCRIPT_STEP_BINARY( Less, HoldsOperands )
            SCRIPT_STEP_BINARY( Greater, HoldsOperands )
            SCRIPT_STEP_BINARY( Or, HoldsOperands )
            SCRIPT_STEP_BINARY( And, HoldsOperands )
            SCRIPT_STEP_BINARY( ShiftLeft, HoldsOperands )
            SCRIPT_STEP_BINARY( ShiftRight, HoldsOperands )
            SCRIPT_STEP_BINARY( LessOrEqual, HoldsOperands )
            SCRIPT_STEP_BINARY( Equal, HoldsOperands )
            SCRIPT_STEP_BINARY( NotEqual, HoldsOperands )
            SCRIPT_STEP_BINARY( GreaterOrEqual, HoldsOperands )
            case Assign:
            case AssignFunction:
            case AssignAdd:
            case AssignSubtract:
            case AssignMultiply: {
                if ( !HoldsTarget( parser ) || !HoldsOperands( parser ) ) return;
                parser->Position = step + 1;
                const int address = parser->Data[parser->DataCount - 2];
                parser->DataCount -= 2;
                const int value = PopOperand( parser );
                if ( *step == AssignAdd ) IntAt( address ) = Compute( Add, IntAt( address ), value );
                else if ( *step == AssignSubtract ) IntAt( address ) = Compute( Subtract, IntAt( address ), value );
                else if ( *step == AssignMultiply ) IntAt( address ) = Compute( Multiply, IntAt( address ), value );
                else IntAt( address ) = value;
                break;
            }
            case AssignDivide: {
                if ( !HoldsTarget( parser ) || !HoldsDivision( parser ) ) return;
                parser->Position = step + 1;
                const int address = parser->Data[parser->DataCount - 2];
                parser->DataCount -= 2;
                const int value = PopOperand( parser );
                IntAt( address ) = IntAt( address ) / value;
                break;
            }
            case AssignPointer: {
                if ( !HoldsTarget( parser ) ) return;
                parser->Position = step + 1;
                const int* top = parser->Data + parser->DataCount;
                const int address = top[-2];
                const int value = top[-4];
                parser->DataCount -= 4;
                IntAt( address ) = value;
                break;
            }
            case AssignInstance: {
                const int count = parser->DataCount;
                if ( count < 2 || count > kDataSize ) return;
                Symbol* target = SymbolAt( parser, parser->Data[count - 1] );
                const Symbol* source = SymbolAt( parser, parser->Data[count - 2] );
                if ( !target || !source ) return;
                parser->Position = step + 1;
                parser->DataCount = count - 2;
                target->Offset = source->Offset;
                break;
            }
            case Plus:
            case Minus:
            case Not:
            case Complement: {
                if ( !HoldsOperand( parser ) ) return;
                parser->Position = step + 1;
                const int value = PopOperand( parser );
                Push( parser, *step == Plus ? value : *step == Minus ? Compute( Subtract, 0, value ) : *step == Not ? !value : ~value, kValue );
                break;
            }
            case Jump:
                parser->Position = parser->Code + Argument( step );
                break;
            case Call:
                if ( !RunKnownFunction( parser, Argument( step ) ) ) return;
                parser->Position = step + 5;
                break;
            case JumpIfFalse:
                if ( !HoldsOperand( parser ) ) return;
                parser->Position = step + 5;
                if ( !PopOperand( parser ) ) parser->Position = parser->Code + Argument( step );
                break;
            case SetInstance: {
                Symbol* symbol = SymbolAt( parser, Argument( step ) );
                const unsigned type = symbol ? symbol->Flags >> 12 & 0xF : Instance;
                if ( type != Prototype && type != Instance ) return;
                parser->Position = step + 5;
                const int address = symbol ? symbol->Offset : 0;
                IntAt( kCurrentInstanceAddress ) = address;
                IntAt( kCurrentInstance ) = address ? reinterpret_cast<int>( symbol ) : 0;
                break;
            }
            default:
                return;
            }
        }
    }

#undef SCRIPT_STEP_BINARY
}
