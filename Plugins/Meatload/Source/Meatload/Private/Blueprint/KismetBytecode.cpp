// Parses in-memory blueprint bytecode (resolved pointers) into expression trees

#include "Blueprint/KismetBytecode.h"

#include "Misc/StringBuilder.h"
#include "UObject/Class.h"
#include "UObject/UnrealType.h"

namespace UE::Meatload
{
const TCHAR* GetTokenName(EExprToken Token)
{
	switch (Token)
	{
#define BR_TOKEN(Name) case Name: return TEXT(#Name);
	BR_TOKEN(EX_LocalVariable) BR_TOKEN(EX_InstanceVariable) BR_TOKEN(EX_DefaultVariable) BR_TOKEN(EX_Return)
	BR_TOKEN(EX_Jump) BR_TOKEN(EX_JumpIfNot) BR_TOKEN(EX_Assert) BR_TOKEN(EX_Nothing) BR_TOKEN(EX_NothingInt32)
	BR_TOKEN(EX_Let) BR_TOKEN(EX_BitFieldConst) BR_TOKEN(EX_ClassContext) BR_TOKEN(EX_MetaCast) BR_TOKEN(EX_LetBool)
	BR_TOKEN(EX_EndParmValue) BR_TOKEN(EX_EndFunctionParms) BR_TOKEN(EX_Self) BR_TOKEN(EX_Skip) BR_TOKEN(EX_Context)
	BR_TOKEN(EX_Context_FailSilent) BR_TOKEN(EX_VirtualFunction) BR_TOKEN(EX_FinalFunction) BR_TOKEN(EX_IntConst)
	BR_TOKEN(EX_FloatConst) BR_TOKEN(EX_StringConst) BR_TOKEN(EX_ObjectConst) BR_TOKEN(EX_NameConst)
	BR_TOKEN(EX_RotationConst) BR_TOKEN(EX_VectorConst) BR_TOKEN(EX_ByteConst) BR_TOKEN(EX_IntZero) BR_TOKEN(EX_IntOne)
	BR_TOKEN(EX_True) BR_TOKEN(EX_False) BR_TOKEN(EX_TextConst) BR_TOKEN(EX_NoObject) BR_TOKEN(EX_TransformConst)
	BR_TOKEN(EX_IntConstByte) BR_TOKEN(EX_NoInterface) BR_TOKEN(EX_DynamicCast) BR_TOKEN(EX_StructConst)
	BR_TOKEN(EX_EndStructConst) BR_TOKEN(EX_SetArray) BR_TOKEN(EX_EndArray) BR_TOKEN(EX_PropertyConst)
	BR_TOKEN(EX_UnicodeStringConst) BR_TOKEN(EX_Int64Const) BR_TOKEN(EX_UInt64Const) BR_TOKEN(EX_DoubleConst)
	BR_TOKEN(EX_Cast) BR_TOKEN(EX_SetSet) BR_TOKEN(EX_EndSet) BR_TOKEN(EX_SetMap) BR_TOKEN(EX_EndMap) BR_TOKEN(EX_SetConst)
	BR_TOKEN(EX_EndSetConst) BR_TOKEN(EX_MapConst) BR_TOKEN(EX_EndMapConst) BR_TOKEN(EX_Vector3fConst)
	BR_TOKEN(EX_StructMemberContext) BR_TOKEN(EX_LetMulticastDelegate) BR_TOKEN(EX_LetDelegate)
	BR_TOKEN(EX_LocalVirtualFunction) BR_TOKEN(EX_LocalFinalFunction) BR_TOKEN(EX_LocalOutVariable)
	BR_TOKEN(EX_DeprecatedOp4A) BR_TOKEN(EX_InstanceDelegate) BR_TOKEN(EX_PushExecutionFlow) BR_TOKEN(EX_PopExecutionFlow)
	BR_TOKEN(EX_ComputedJump) BR_TOKEN(EX_PopExecutionFlowIfNot) BR_TOKEN(EX_Breakpoint) BR_TOKEN(EX_InterfaceContext)
	BR_TOKEN(EX_ObjToInterfaceCast) BR_TOKEN(EX_EndOfScript) BR_TOKEN(EX_CrossInterfaceCast) BR_TOKEN(EX_InterfaceToObjCast)
	BR_TOKEN(EX_WireTracepoint) BR_TOKEN(EX_SkipOffsetConst) BR_TOKEN(EX_AddMulticastDelegate)
	BR_TOKEN(EX_ClearMulticastDelegate) BR_TOKEN(EX_Tracepoint) BR_TOKEN(EX_LetObj) BR_TOKEN(EX_LetWeakObjPtr)
	BR_TOKEN(EX_BindDelegate) BR_TOKEN(EX_RemoveMulticastDelegate) BR_TOKEN(EX_CallMulticastDelegate)
	BR_TOKEN(EX_LetValueOnPersistentFrame) BR_TOKEN(EX_ArrayConst) BR_TOKEN(EX_EndArrayConst) BR_TOKEN(EX_SoftObjectConst)
	BR_TOKEN(EX_CallMath) BR_TOKEN(EX_SwitchValue) BR_TOKEN(EX_InstrumentationEvent) BR_TOKEN(EX_ArrayGetByRef)
	BR_TOKEN(EX_ClassSparseDataVariable) BR_TOKEN(EX_FieldPathConst) BR_TOKEN(EX_AutoRtfmTransact)
	BR_TOKEN(EX_AutoRtfmStopTransact) BR_TOKEN(EX_AutoRtfmAbortIfNot)
#undef BR_TOKEN
	default: return TEXT("EX_Unknown");
	}
}

bool FKExpr::IsCall() const
{
	switch (Token)
	{
	case EX_FinalFunction:
	case EX_VirtualFunction:
	case EX_LocalFinalFunction:
	case EX_LocalVirtualFunction:
	case EX_CallMath:
		return true;
	default:
		return false;
	}
}

bool FKExpr::IsVariable() const
{
	switch (Token)
	{
	case EX_LocalVariable:
	case EX_InstanceVariable:
	case EX_DefaultVariable:
	case EX_LocalOutVariable:
	case EX_ClassSparseDataVariable:
		return true;
	default:
		return false;
	}
}

bool FKExpr::IsLiteral() const
{
	switch (Token)
	{
	case EX_IntConst: case EX_FloatConst: case EX_StringConst: case EX_ObjectConst: case EX_NameConst:
	case EX_RotationConst: case EX_VectorConst: case EX_ByteConst: case EX_IntZero: case EX_IntOne:
	case EX_True: case EX_False: case EX_TextConst: case EX_NoObject: case EX_TransformConst:
	case EX_IntConstByte: case EX_NoInterface: case EX_StructConst: case EX_UnicodeStringConst:
	case EX_Int64Const: case EX_UInt64Const: case EX_DoubleConst: case EX_ArrayConst: case EX_SetConst:
	case EX_MapConst: case EX_Vector3fConst: case EX_SoftObjectConst: case EX_BitFieldConst:
	case EX_PropertyConst: case EX_FieldPathConst: case EX_SkipOffsetConst:
		return true;
	case EX_Cast:
		return Children.Num() == 1 && Children[0]->IsLiteral();
	default:
		return false;
	}
}

FName FKExpr::GetVariableName() const
{
	return IsVariable() && Property ? Property->GetFName() : NAME_None;
}

FString FKExpr::Describe() const
{
	TStringBuilder<256> Out;
	Out << GetTokenName(Token);
	if (Property)
	{
		Out << TEXT(" ") << Property->GetName();
	}
	if (Object)
	{
		Out << TEXT(" ") << Object->GetName();
	}
	if (!Name.IsNone())
	{
		Out << TEXT(" '") << Name.ToString() << TEXT("'");
	}
	switch (Token)
	{
	case EX_IntConst: case EX_IntConstByte: case EX_Int64Const: case EX_UInt64Const: case EX_ByteConst:
		Out << TEXT(" ") << Int;
		break;
	case EX_FloatConst: case EX_DoubleConst:
		Out << TEXT(" ") << FString::SanitizeFloat(Double);
		break;
	case EX_StringConst: case EX_UnicodeStringConst: case EX_TextConst:
		Out << TEXT(" \"") << String << TEXT("\"");
		break;
	case EX_Jump: case EX_JumpIfNot: case EX_PushExecutionFlow: case EX_SkipOffsetConst:
		Out << TEXT(" -> ") << Skip;
		break;
	case EX_Cast:
		Out << TEXT(" type ") << (int32)Byte;
		break;
	default:
		break;
	}
	return FString(Out);
}

bool FKScript::CanRead(int32 Num) const
{
	return !bFailed && Pos + Num <= Size;
}

uint8 FKScript::ReadByte()
{
	if (!CanRead(1))
	{
		bFailed = true;
		return 0;
	}
	return Data[Pos++];
}

uint16 FKScript::ReadWord()
{
	uint16 Value = 0;
	if (!CanRead(2))
	{
		bFailed = true;
		return 0;
	}
	FMemory::Memcpy(&Value, Data + Pos, 2);
	Pos += 2;
	return Value;
}

int32 FKScript::ReadInt()
{
	int32 Value = 0;
	if (!CanRead(4))
	{
		bFailed = true;
		return 0;
	}
	FMemory::Memcpy(&Value, Data + Pos, 4);
	Pos += 4;
	return Value;
}

uint64 FKScript::ReadQWord()
{
	uint64 Value = 0;
	if (!CanRead(8))
	{
		bFailed = true;
		return 0;
	}
	FMemory::Memcpy(&Value, Data + Pos, 8);
	Pos += 8;
	return Value;
}

float FKScript::ReadFloat()
{
	const int32 Bits = ReadInt();
	float Value;
	FMemory::Memcpy(&Value, &Bits, 4);
	return Value;
}

double FKScript::ReadDouble()
{
	const uint64 Bits = ReadQWord();
	double Value;
	FMemory::Memcpy(&Value, &Bits, 8);
	return Value;
}

FName FKScript::ReadName()
{
	if (!CanRead(sizeof(FScriptName)))
	{
		bFailed = true;
		return NAME_None;
	}
	FScriptName Value;
	FMemory::Memcpy(&Value, Data + Pos, sizeof(FScriptName));
	Pos += sizeof(FScriptName);
	return ScriptNameToName(Value);
}

FString FKScript::ReadString()
{
	const EExprToken Opcode = (EExprToken)ReadByte();
	FString Result;
	if (Opcode == EX_StringConst)
	{
		while (!bFailed)
		{
			const uint8 Char = ReadByte();
			if (Char == 0)
			{
				break;
			}
			Result.AppendChar((ANSICHAR)Char);
		}
	}
	else if (Opcode == EX_UnicodeStringConst)
	{
		while (!bFailed)
		{
			const uint16 Char = ReadWord();
			if (Char == 0)
			{
				break;
			}
			Result.AppendChar((TCHAR)Char);
		}
		StringConv::InlineCombineSurrogates(Result);
	}
	else
	{
		bFailed = true;
		Error = FString::Printf(TEXT("expected a string literal at %d, got %s"), Pos - 1, GetTokenName(Opcode));
	}
	return Result;
}

// UE5 (large world coordinates) writes vector, rotator and quat constants as doubles, UE4 as floats
#if MEATLOAD_UE5
#define MEATLOAD_READ_REAL ReadDouble
#else
#define MEATLOAD_READ_REAL ReadFloat
#endif

FVector FKScript::ReadVector()
{
	FVector Value;
	Value.X = MEATLOAD_READ_REAL();
	Value.Y = MEATLOAD_READ_REAL();
	Value.Z = MEATLOAD_READ_REAL();
	return Value;
}

FRotator FKScript::ReadRotator()
{
	FRotator Value;
	Value.Pitch = MEATLOAD_READ_REAL();
	Value.Yaw = MEATLOAD_READ_REAL();
	Value.Roll = MEATLOAD_READ_REAL();
	return Value;
}

FQuat FKScript::ReadQuat()
{
	FQuat Value;
	Value.X = MEATLOAD_READ_REAL();
	Value.Y = MEATLOAD_READ_REAL();
	Value.Z = MEATLOAD_READ_REAL();
	Value.W = MEATLOAD_READ_REAL();
	return Value;
}

#undef MEATLOAD_READ_REAL

uint32 FKScript::ReadSkip()
{
	static_assert(sizeof(CodeSkipSizeType) == 4, "Update the skip reader for the new size.");
	return (uint32)ReadInt();
}

bool FKScript::ReadUntil(EExprToken Terminator, TArray<FKExprPtr>& OutChildren)
{
	while (!bFailed)
	{
		FKExprPtr Child = ReadExpr();
		if (!Child)
		{
			return false;
		}
		if (Child->Token == Terminator)
		{
			return true;
		}
		OutChildren.Add(Child);
	}
	return false;
}

FKExprPtr FKScript::ReadExpr()
{
	if (!CanRead(1))
	{
		bFailed = true;
		if (Error.IsEmpty())
		{
			Error = TEXT("unexpected end of script");
		}
		return nullptr;
	}

	FKExprPtr Expr = MakeShared<FKExpr>();
	Expr->Offset = Pos;
	Expr->Token = (EExprToken)ReadByte();

	auto Child = [this, &Expr]()
	{
		FKExprPtr Sub = ReadExpr();
		if (Sub)
		{
			Expr->Children.Add(Sub);
		}
		return Sub.IsValid();
	};

	switch (Expr->Token)
	{
	case EX_LocalVariable:
	case EX_InstanceVariable:
	case EX_DefaultVariable:
	case EX_LocalOutVariable:
	case EX_ClassSparseDataVariable:
	case EX_PropertyConst:
		Expr->Property = ReadPointer<FProperty>();
		break;

	case EX_Return:
	case EX_ComputedJump:
	case EX_InterfaceContext:
	case EX_SoftObjectConst:
	case EX_FieldPathConst:
	case EX_ClearMulticastDelegate:
	case EX_PopExecutionFlowIfNot:
	case EX_AutoRtfmAbortIfNot:
		Child();
		break;

	case EX_Jump:
	case EX_PushExecutionFlow:
	case EX_SkipOffsetConst:
		Expr->Skip = ReadSkip();
		break;

	case EX_JumpIfNot:
		Expr->Skip = ReadSkip();
		Child();
		break;

	case EX_Assert:
		Expr->Int = ReadWord();
		Expr->Byte = ReadByte();
		Child();
		break;

	case EX_Skip:
		Expr->Skip = ReadSkip();
		Child();
		break;

	case EX_NothingInt32:
		Expr->Int = ReadInt();
		break;

	case EX_Let:
		Expr->Property = ReadPointer<FProperty>();
		Child();
		Child();
		break;

	case EX_LetObj:
	case EX_LetWeakObjPtr:
	case EX_LetBool:
	case EX_LetDelegate:
	case EX_LetMulticastDelegate:
	case EX_AddMulticastDelegate:
	case EX_RemoveMulticastDelegate:
	case EX_ArrayGetByRef:
		Child();
		Child();
		break;

	case EX_LetValueOnPersistentFrame:
	case EX_StructMemberContext:
		Expr->Property = ReadPointer<FProperty>();
		Child();
		break;

	case EX_BitFieldConst:
		Expr->Property = ReadPointer<FProperty>();
		Expr->Int = ReadByte();
		break;

	case EX_ClassContext:
	case EX_Context:
	case EX_Context_FailSilent:
	{
		Child();
		Expr->Skip = ReadSkip();
		FField* Field = ReadPointer<FField>();
		Expr->Property = Field ? CastField<FProperty>(Field) : nullptr;
		Child();
		break;
	}

	case EX_FinalFunction:
	case EX_LocalFinalFunction:
	case EX_CallMath:
		Expr->Object = ReadPointer<UStruct>();
		ReadUntil(EX_EndFunctionParms, Expr->Children);
		break;

	case EX_VirtualFunction:
	case EX_LocalVirtualFunction:
		Expr->Name = ReadName();
		ReadUntil(EX_EndFunctionParms, Expr->Children);
		break;

	case EX_CallMulticastDelegate:
		Expr->Object = ReadPointer<UStruct>();
		Child();
		ReadUntil(EX_EndFunctionParms, Expr->Children);
		break;

	case EX_IntConst:
		Expr->Int = ReadInt();
		break;
	case EX_Int64Const:
		Expr->Int = (int64)ReadQWord();
		break;
	case EX_UInt64Const:
		Expr->Int = (int64)ReadQWord();
		break;
	case EX_FloatConst:
		Expr->Double = ReadFloat();
		break;
	case EX_DoubleConst:
		Expr->Double = ReadDouble();
		break;
	case EX_ByteConst:
	case EX_IntConstByte:
		Expr->Int = ReadByte();
		break;
	case EX_IntZero:
		Expr->Int = 0;
		break;
	case EX_IntOne:
		Expr->Int = 1;
		break;
	case EX_True:
		Expr->Int = 1;
		break;
	case EX_False:
		Expr->Int = 0;
		break;

	case EX_StringConst:
	case EX_UnicodeStringConst:
		Pos--;
		Expr->String = ReadString();
		break;

	case EX_TextConst:
		Expr->TextType = (EBlueprintTextLiteralType)ReadByte();
		switch (Expr->TextType)
		{
		case EBlueprintTextLiteralType::Empty:
			break;
		case EBlueprintTextLiteralType::LocalizedText:
			Expr->String = ReadString();
			Expr->TextKey = ReadString();
			Expr->TextNamespace = ReadString();
			break;
		case EBlueprintTextLiteralType::InvariantText:
		case EBlueprintTextLiteralType::LiteralString:
			Expr->String = ReadString();
			break;
		case EBlueprintTextLiteralType::StringTableEntry:
			Expr->Object = ReadPointer<UObject>();
			Expr->TextNamespace = ReadString();
			Expr->TextKey = ReadString();
			break;
		default:
			bFailed = true;
			Error = FString::Printf(TEXT("unknown text literal type %d at %d"), (int32)Expr->TextType, Expr->Offset);
			break;
		}
		break;

	case EX_ObjectConst:
		Expr->Object = ReadPointer<UObject>();
		break;

	case EX_NameConst:
		Expr->Name = ReadName();
		break;

	case EX_RotationConst:
		Expr->Rotator = ReadRotator();
		break;
	case EX_VectorConst:
	case EX_Vector3fConst:
		Expr->Vector = ReadVector();
		break;
	case EX_TransformConst:
	{
		const FQuat Rotation = ReadQuat();
		const FVector Translation = ReadVector();
		const FVector Scale = ReadVector();
		Expr->Transform = FTransform(Rotation, Translation, Scale);
		break;
	}

	case EX_StructConst:
		Expr->Object = ReadPointer<UScriptStruct>();
		Expr->Int = ReadInt();
		ReadUntil(EX_EndStructConst, Expr->Children);
		break;

	case EX_SetArray:
		Child();
		ReadUntil(EX_EndArray, Expr->Children);
		break;
	case EX_SetSet:
		Child();
		Expr->Int = ReadInt();
		ReadUntil(EX_EndSet, Expr->Children);
		break;
	case EX_SetMap:
		Child();
		Expr->Int = ReadInt();
		ReadUntil(EX_EndMap, Expr->Children);
		break;
	case EX_ArrayConst:
		Expr->Property = ReadPointer<FProperty>();
		Expr->Int = ReadInt();
		ReadUntil(EX_EndArrayConst, Expr->Children);
		break;
	case EX_SetConst:
		Expr->Property = ReadPointer<FProperty>();
		Expr->Int = ReadInt();
		ReadUntil(EX_EndSetConst, Expr->Children);
		break;
	case EX_MapConst:
		Expr->Property = ReadPointer<FProperty>();
		Expr->Property2 = ReadPointer<FProperty>();
		Expr->Int = ReadInt();
		ReadUntil(EX_EndMapConst, Expr->Children);
		break;

	case EX_Cast:
		Expr->Byte = ReadByte();
		Child();
		break;

	case EX_ObjToInterfaceCast:
	case EX_CrossInterfaceCast:
	case EX_InterfaceToObjCast:
	case EX_MetaCast:
	case EX_DynamicCast:
		Expr->Object = ReadPointer<UClass>();
		Child();
		break;

	case EX_InstanceDelegate:
		Expr->Name = ReadName();
		break;
	case EX_BindDelegate:
		Expr->Name = ReadName();
		Child();
		Child();
		break;

	case EX_SwitchValue:
	{
		Expr->NumCases = ReadWord();
		Expr->Skip = ReadSkip();
		Child();
		for (int32 Index = 0; Index < Expr->NumCases && !bFailed; ++Index)
		{
			Child();
			ReadSkip();
			Child();
		}
		Child();
		break;
	}

	case EX_InstrumentationEvent:
		Expr->Byte = ReadByte();
		break;

	case EX_AutoRtfmTransact:
		Expr->Int = ReadInt();
		Expr->Skip = ReadSkip();
		ReadUntil(EX_AutoRtfmStopTransact, Expr->Children);
		break;
	case EX_AutoRtfmStopTransact:
		Expr->Int = ReadInt();
		Expr->Byte = ReadByte();
		break;

	case EX_Nothing:
	case EX_DeprecatedOp4A:
	case EX_EndOfScript:
	case EX_EndFunctionParms:
	case EX_EndStructConst:
	case EX_EndArray:
	case EX_EndArrayConst:
	case EX_EndSet:
	case EX_EndSetConst:
	case EX_EndMap:
	case EX_EndMapConst:
	case EX_NoObject:
	case EX_NoInterface:
	case EX_Self:
	case EX_EndParmValue:
	case EX_PopExecutionFlow:
	case EX_Breakpoint:
	case EX_WireTracepoint:
	case EX_Tracepoint:
		break;

	default:
		bFailed = true;
		Error = FString::Printf(TEXT("unknown opcode 0x%02X at %d"), (int32)Expr->Token, Expr->Offset);
		return nullptr;
	}

	if (bFailed)
	{
		if (Error.IsEmpty())
		{
			Error = FString::Printf(TEXT("truncated %s at %d"), GetTokenName(Expr->Token), Expr->Offset);
		}
		return nullptr;
	}
	return Expr;
}

bool FKScript::Parse(const UFunction* InFunction, FString& OutError)
{
	Function = InFunction;
	Statements.Reset();
	StatementByOffset.Reset();
	bFailed = false;
	Error.Reset();
	Pos = 0;
	if (!Function)
	{
		OutError = TEXT("no function");
		return false;
	}

	Data = Function->Script.GetData();
	Size = Function->Script.Num();
	while (Pos < Size)
	{
		FKExprPtr Statement = ReadExpr();
		if (!Statement)
		{
			OutError = FString::Printf(TEXT("%s: %s"), *Function->GetName(), *Error);
			return false;
		}
		StatementByOffset.Add(Statement->Offset, Statements.Num());
		Statements.Add(Statement);
		if (Statement->Token == EX_EndOfScript)
		{
			break;
		}
	}
	return true;
}

int32 FKScript::FindStatementAt(int32 Offset) const
{
	const int32* Index = StatementByOffset.Find(Offset);
	return Index ? *Index : INDEX_NONE;
}

namespace
{
	void DumpExpr(const FKExpr& Expr, int32 Depth, FStringBuilderBase& Out)
	{
		for (int32 Indent = 0; Indent < Depth; ++Indent)
		{
			Out << TEXT("  ");
		}
		Out.Appendf(TEXT("[%d] "), Expr.Offset);
		Out << Expr.Describe() << TEXT("\n");
		for (const FKExprPtr& Child : Expr.Children)
		{
			DumpExpr(*Child, Depth + 1, Out);
		}
	}
}

FString FKScript::Dump() const
{
	TStringBuilder<4096> Out;
	Out << (Function ? Function->GetPathName() : FString(TEXT("None"))) << TEXT("\n");
	for (const FKExprPtr& Statement : Statements)
	{
		DumpExpr(*Statement, 1, Out);
	}
	return FString(Out);
}
}
