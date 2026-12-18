// Parses in-memory blueprint bytecode (resolved pointers) into expression trees

#pragma once

#include "CoreMinimal.h"
#include "UObject/Script.h"
#include "MeatloadCompat.h"

class FProperty;
class UFunction;

namespace UE::Meatload
{
	struct FKExpr;
	using FKExprPtr = TSharedPtr<FKExpr>;

	struct FKExpr
	{
		EExprToken Token = EX_Nothing;

		// Byte offset of the opcode in the function's script
		int32 Offset = 0;

		// Sub expressions, in bytecode order. Calls and containers exclude their terminator token
		TArray<FKExprPtr> Children;

		// Variable, Let, StructMemberContext, Context r-value, container element/key property
		FProperty* Property = nullptr;
		// Map value property
		FProperty* Property2 = nullptr;
		// Called function, cast class, struct type, object literal, string table
		UObject* Object = nullptr;

		// Virtual function, delegate function and name literal
		FName Name;
		// String literal, text source string
		FString String;
		// Text key/namespace or string table id/key
		FString TextKey;
		FString TextNamespace;
		EBlueprintTextLiteralType TextType = EBlueprintTextLiteralType::Empty;

		int64 Int = 0;
		double Double = 0.0;
		FVector Vector = FVector::ZeroVector;
		FRotator Rotator = FRotator::ZeroRotator;
		FTransform Transform = FTransform::Identity;

		// Jump target, context skip, skip offset literal, EX_Cast conversion type, instrumentation type
		uint32 Skip = 0;
		uint8 Byte = 0;

		// EX_SwitchValue: Children = [Index, Case0Value, Case0Result, ..., Default]
		int32 NumCases = 0;

		bool IsCall() const;
		bool IsVariable() const;
		bool IsLiteral() const;

		// The FName of the variable property, or None
		FName GetVariableName() const;

		// One line description for logs
		FString Describe() const;
	};

	class FKScript
	{
	public:
		// Parses Function->Script. Returns false and fills OutError on malformed or unsupported bytecode
		bool Parse(const UFunction* InFunction, FString& OutError);

		const UFunction* GetFunction() const { return Function; }
		const TArray<FKExprPtr>& GetStatements() const { return Statements; }

		// Index of the statement starting exactly at Offset, or INDEX_NONE
		int32 FindStatementAt(int32 Offset) const;

		// Multi line disassembly, for diagnostics
		FString Dump() const;

	private:
		FKExprPtr ReadExpr();
		bool ReadUntil(EExprToken Terminator, TArray<FKExprPtr>& OutChildren);

		bool CanRead(int32 Num) const;
		uint8 ReadByte();
		uint16 ReadWord();
		int32 ReadInt();
		uint64 ReadQWord();
		float ReadFloat();
		double ReadDouble();
		FName ReadName();
		FString ReadString();
		FVector ReadVector();
		FRotator ReadRotator();
		FQuat ReadQuat();
		uint32 ReadSkip();
		template<typename T> T* ReadPointer() { return reinterpret_cast<T*>(ReadQWord()); }

		const UFunction* Function = nullptr;
		const uint8* Data = nullptr;
		int32 Size = 0;
		int32 Pos = 0;
		bool bFailed = false;
		FString Error;

		TArray<FKExprPtr> Statements;
		TMap<int32, int32> StatementByOffset;
	};

	// Token name for diagnostics, e.g. "EX_Let"
	const TCHAR* GetTokenName(EExprToken Token);
}
