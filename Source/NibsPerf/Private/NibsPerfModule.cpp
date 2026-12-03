#include "NibsPerfModule.h"

#include "NibsPerfLog.h"
#include "Modules/ModuleManager.h"

DEFINE_LOG_CATEGORY(LogNibsPerf);

void FNibsPerfModule::StartupModule()
{
	UE_LOG(LogNibsPerf, Log, TEXT("NibsPerf module started"));
}

void FNibsPerfModule::ShutdownModule()
{
	UE_LOG(LogNibsPerf, Log, TEXT("NibsPerf module shutdown"));
}

IMPLEMENT_MODULE(FNibsPerfModule, NibsPerf)