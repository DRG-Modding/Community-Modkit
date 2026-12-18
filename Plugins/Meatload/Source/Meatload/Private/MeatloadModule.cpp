// Module startup for Meatload, which rebuilds editable assets from cooked ones

#include "Blueprint/ScriptGraphBuilder.h"
#include "Interfaces/IPluginManager.h"
#include "Modules/ModuleManager.h"

class FMeatloadModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		// Game classes made from reflection data exist once the post engine init plugins have loaded
		UE::Meatload::ApplyStoredCustomStructureParams();
		IPluginManager::Get().OnLoadingPhaseComplete().AddLambda([](ELoadingPhase::Type Phase, bool)
		{
			if (Phase == ELoadingPhase::PostEngineInit)
			{
				UE::Meatload::ApplyStoredCustomStructureParams();
			}
		});
	}
};

IMPLEMENT_MODULE(FMeatloadModule, Meatload);
