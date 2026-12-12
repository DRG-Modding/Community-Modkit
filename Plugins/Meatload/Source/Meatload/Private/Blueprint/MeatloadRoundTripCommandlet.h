// Commandlet that snapshots source blueprints and checks how accurately their cooked versions are rebuilt

#pragma once

#include "Commandlets/Commandlet.h"

#include "MeatloadRoundTripCommandlet.generated.h"

/**
 * Snapshot uncooked source blueprints:
 *   -run=MeatloadRoundTrip -Snapshot -Path=/Game/Mods/BPRoundTrip -Out=<golden dir>
 * Rebuild their cooked versions and compare against the snapshots:
 *   -run=MeatloadRoundTrip -Verify -Golden=<golden dir> -OutPath=/Game/RoundTripOut -Report=<report dir> [-NoSave]
 */
UCLASS()
class UMeatloadRoundTripCommandlet : public UCommandlet
{
	GENERATED_BODY()

public:
	UMeatloadRoundTripCommandlet();

	virtual int32 Main(const FString& Params) override;

private:
	int32 RunSnapshot(const FString& Params);
	int32 RunVerify(const FString& Params);
	int32 RunDump(const FString& Params);
};
