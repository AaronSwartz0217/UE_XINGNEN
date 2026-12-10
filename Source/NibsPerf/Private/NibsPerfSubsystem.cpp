#include "NibsPerfSubsystem.h"

#include "NibsPerfCsvWriter.h"
#include "NibsPerfLog.h"
#include "NibsPerfPanelActor.h"
#include "NibsPerfSampler.h"

#include "Engine/GameInstance.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "Camera/PlayerCameraManager.h"
#include "Components/InputComponent.h"
#include "Components/PrimitiveComponent.h"
#include "Components/SceneComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "DrawDebugHelpers.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "HAL/IConsoleManager.h"
#include "InputCoreTypes.h"
#include "Kismet/GameplayStatics.h"
#include "Materials/Material.h"
#include "Materials/MaterialInterface.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "MotionControllerComponent.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

static TAutoConsoleVariable<int32> CVarNibsPerfEnable(
	TEXT("nibs.Perf.Enable"), 1,
	TEXT("NibsPerf 采集总开关，0 关闭全部采样与面板"), ECVF_Default);

static TAutoConsoleVariable<int32> CVarNibsPerfHud(
	TEXT("nibs.Perf.Hud"), 0,
	TEXT("NibsPerf 面板显隐，Shipping 下默认值由配置提供"), ECVF_Default);

static TAutoConsoleVariable<int32> CVarNibsPerfLog(
	TEXT("nibs.Perf.Log"), 1,
	TEXT("NibsPerf CSV 落盘开关"), ECVF_Default);

namespace
{
	const TCHAR* VerdictText(ENibsPerfVerdict V)
	{
		switch (V)
		{
		case ENibsPerfVerdict::Pass: return TEXT("PASS");
		case ENibsPerfVerdict::Warn: return TEXT("WARN");
		case ENibsPerfVerdict::Fail: return TEXT("FAIL");
		case ENibsPerfVerdict::Veto: return TEXT("VETO");
		default: return TEXT("UNKNOWN");
		}
	}

	FString MakeLevelKey(const UWorld* World)
	{
		FString Name = UWorld::RemovePIEPrefix(World->GetMapName());
		Name.ReplaceInline(TEXT("/"), TEXT("_"));
		Name.ReplaceInline(TEXT(":"), TEXT("_"));
		Name.ReplaceInline(TEXT(" "), TEXT("_"));
		return Name;
	}
}

bool UNibsPerfSubsystem::ShouldCreateSubsystem(UObject* Outer) const
{
	return true;
}

void UNibsPerfSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	const UNibsPerfSettings& Settings = UNibsPerfSettings::Get();

	Sampler = new FNibsPerfSampler();
	Csv = new FNibsPerfCsvWriter();

	// bEnableOnStartup 只决定启动默认值，运行中仍可用 nibs.Perf.Enable 临时开启
	CVarNibsPerfEnable.AsVariable()->Set(Settings.bEnableOnStartup ? 1 : 0, ECVF_SetByCode);

	bHudVisible = Settings.bHudVisibleOnStartup;
	CVarNibsPerfHud.AsVariable()->Set(bHudVisible ? 1 : 0, ECVF_SetByCode);

	// 供日志分析使用：执行 nibs.Perf.Dump 会把当前快照整段打进日志
	DumpCommand = IConsoleManager::Get().RegisterConsoleCommand(
		TEXT("nibs.Perf.Dump"),
		TEXT("Dump the current NibsPerf snapshot into the log"),
		FConsoleCommandDelegate::CreateLambda([this]() { LogSnapshot(); }),
		ECVF_Default);

	DumpTexturesCommand = IConsoleManager::Get().RegisterConsoleCommand(
		TEXT("nibs.Perf.DumpTextures"),
		TEXT("Dump loaded Texture2D resources with sizes into NibsPerf/Textures_<time>_<tag>.csv"),
		FConsoleCommandWithArgsDelegate::CreateUObject(this, &UNibsPerfSubsystem::DumpTextures),
		ECVF_Default);

	UE_LOG(LogNibsPerf, Log, TEXT("UNibsPerfSubsystem initialized (hud=%d, log=%d)"),
		bHudVisible ? 1 : 0, Settings.bLogOnStartup ? 1 : 0);
}

void UNibsPerfSubsystem::Deinitialize()
{
	if (DumpCommand)
	{
		IConsoleManager::Get().UnregisterConsoleObject(DumpCommand);
		DumpCommand = nullptr;
	}

	if (DumpTexturesCommand)
	{
		IConsoleManager::Get().UnregisterConsoleObject(DumpTexturesCommand);
		DumpTexturesCommand = nullptr;
	}

	if (Csv)
	{
		if (Csv->IsActive() && Sampler)
		{
			Csv->End(Sampler->GetSnapshot());
			LogSummaryLine();
		}
		delete Csv;
		Csv = nullptr;
	}

	RestoreMarkedMaterials();
	PopProbeInput();

	if (PanelActor)
	{
		PanelActor->Destroy();
		PanelActor = nullptr;
	}

	delete Sampler;
	Sampler = nullptr;

	Super::Deinitialize();
}

UNibsPerfSubsystem* UNibsPerfSubsystem::Get(const UObject* WorldContextObject)
{
	if (const UGameInstance* GameInstance = UGameplayStatics::GetGameInstance(WorldContextObject))
	{
		return GameInstance->GetSubsystem<UNibsPerfSubsystem>();
	}
	return nullptr;
}

UWorld* UNibsPerfSubsystem::GetTickableGameObjectWorld() const
{
	return GetGameInstance() ? GetGameInstance()->GetWorld() : nullptr;
}

TStatId UNibsPerfSubsystem::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(UNibsPerfSubsystem, STATGROUP_Tickables);
}

bool UNibsPerfSubsystem::IsTickable() const
{
	if (IsTemplate() || !Sampler)
	{
		return false;
	}
	const UWorld* World = GetTickableGameObjectWorld();
	return World && World->IsGameWorld();
}

void UNibsPerfSubsystem::Tick(float DeltaTime)
{
	if (!Sampler)
	{
		return;
	}

	if (CVarNibsPerfEnable.GetValueOnGameThread() == 0)
	{
		if (bHudVisible)
		{
			SetHudVisible(false);
		}
		return;
	}

	UWorld* World = GetTickableGameObjectWorld();
	if (!World)
	{
		return;
	}

	const UNibsPerfSettings& Settings = UNibsPerfSettings::Get();

	// 全程记录模式：首次进入游戏世界就开记录
	if (!Settings.bRecordOnlyWhenHudVisible && !bRecording)
	{
		StartRecording();
	}

	const bool bWantedHud = CVarNibsPerfHud.GetValueOnGameThread() != 0;
	if (bWantedHud != bHudVisible)
	{
		SetHudVisible(bWantedHud);
	}

	// 按键始终解析：面板隐藏时也要能靠手柄唤出
	if (APlayerController* PC = World->GetFirstPlayerController())
	{
		// 启动即显示面板时，初始化阶段不会走 SetHudVisible，这里补压探针输入
		if (bHudVisible && !ProbeInputComponent)
		{
			PushProbeInput();
		}
		if (UNibsPerfSettings::Get().bEnableLongPressToggle)
		{
			UpdateToggleInput(PC, DeltaTime);
		}
		UpdatePageInput(PC);
		UpdateRecordInput(PC);
		UpdateProbeInput(PC);
	}

	const bool bShouldSample = bHudVisible || bRecording || !Settings.bRecordOnlyWhenHudVisible;

	if (bHudVisible)
	{
		EnsurePanelActor();
	}

	// 未唤起且未在记录时，不采样、不写 CSV
	if (!bShouldSample)
	{
		return;
	}

	// 关卡切换：先用旧会话的最后一帧快照收尾，再让采集器重置，避免 summary 被清零
	const FString WorldLevelKey = MakeLevelKey(World);
	if (Csv && Csv->IsActive() && !ActiveCsvLevel.IsEmpty() && WorldLevelKey != ActiveCsvLevel)
	{
		Csv->End(Sampler->GetSnapshot());
		LogSummaryLine();
		ActiveCsvLevel.Reset();
	}

	Sampler->Tick(World, DeltaTime);

	if (bRecording)
	{
		UpdateCsv(DeltaTime);
	}
}

void UNibsPerfSubsystem::EnsurePanelActor()
{
	if (bHudVisible && !PanelActor)
	{
		UWorld* World = GetTickableGameObjectWorld();
		if (World && World->IsGameWorld())
		{
			if (ANibsPerfPanelActor* Actor = World->SpawnActor<ANibsPerfPanelActor>())
			{
				Actor->InitializePanel(this);
				PanelActor = Actor;
				UE_LOG(LogNibsPerf, Log, TEXT("Perf panel spawned"));
			}
		}
	}
	else if (!bHudVisible && PanelActor)
	{
		PanelActor->Destroy();
		PanelActor = nullptr;
		UE_LOG(LogNibsPerf, Log, TEXT("Perf panel destroyed"));
	}
}

void UNibsPerfSubsystem::UpdateToggleInput(APlayerController* PC, float DeltaTime)
{
	const UNibsPerfSettings& Settings = UNibsPerfSettings::Get();

	bool bAnyDown = false;
	for (const FString& KeyName : Settings.ToggleInputKeys)
	{
		const FKey Key(*KeyName);
		if (Key.IsValid() && PC->IsInputKeyDown(Key))
		{
			bAnyDown = true;
			break;
		}
	}

	if (!bAnyDown)
	{
		bToggleKeyWasDown = false;
		LongPressHeld = 0.f;
		return;
	}

	if (!Settings.bLongPressToggle)
	{
		// 短按：只在按下的那一帧切换，避免连发
		if (!bToggleKeyWasDown)
		{
			bToggleKeyWasDown = true;
			ToggleHud();
			UE_LOG(LogNibsPerf, Log, TEXT("HUD toggled by key -> %d"), bHudVisible ? 1 : 0);
		}
		return;
	}

	bToggleKeyWasDown = true;
	LongPressHeld += DeltaTime;
	if (LongPressHeld >= Settings.LongPressSeconds)
	{
		LongPressHeld = 0.f;
		ToggleHud();
		UE_LOG(LogNibsPerf, Log, TEXT("HUD toggled by long press -> %d"), bHudVisible ? 1 : 0);
	}
}

void UNibsPerfSubsystem::UpdatePageInput(APlayerController* PC)
{
	if (PC->WasInputKeyJustPressed(EKeys::One))
	{
		SetPage(ENibsPerfPage::Overview);
	}
	else if (PC->WasInputKeyJustPressed(EKeys::Two))
	{
		SetPage(ENibsPerfPage::Geometry);
	}
	else if (PC->WasInputKeyJustPressed(EKeys::Three))
	{
		SetPage(ENibsPerfPage::Memory);
	}
	else if (PC->WasInputKeyJustPressed(EKeys::Four))
	{
		SetPage(ENibsPerfPage::Inspect);
	}

	const float AxisX = PC->GetInputAnalogKeyState(EKeys::OculusTouch_Left_Thumbstick_X);
	if (AxisX > 0.7f && !bStickActive)
	{
		CyclePage(1);
		bStickActive = true;
	}
	else if (AxisX < -0.7f && !bStickActive)
	{
		CyclePage(-1);
		bStickActive = true;
	}
	else if (FMath::Abs(AxisX) < 0.3f)
	{
		bStickActive = false;
	}
}

void UNibsPerfSubsystem::UpdateCsv(float DeltaTime)
{
	if (!Csv || !Sampler)
	{
		return;
	}

	const FNibsPerfSnapshot& Snapshot = Sampler->GetSnapshot();
	const bool bLogEnabled = CVarNibsPerfLog.GetValueOnGameThread() != 0;

	if (Snapshot.LevelName != ActiveCsvLevel)
	{
		if (Csv->IsActive())
		{
			Csv->End(Snapshot);
		}
		ActiveCsvLevel = Snapshot.LevelName;
		if (bLogEnabled)
		{
			Csv->Begin(Snapshot);
		}
	}
	else if (bLogEnabled && !Csv->IsActive() && Snapshot.FrameCount > 0)
	{
		Csv->Begin(Snapshot);
	}

	CsvAccum += DeltaTime;
	if (CsvAccum < 1.f)
	{
		return;
	}
	CsvAccum = 0.f;

	if (Csv->IsActive())
	{
		Csv->AddFrameRow(Snapshot);
	}

	for (const FNibsPerfEvent& Event : Sampler->ConsumeEvents())
	{
		// 同步打日志，便于 adb logcat -s LogNibsPerf 直接抓事件
		UE_LOG(LogNibsPerf, Warning, TEXT("EVENT %s metric=%s value=%s threshold=%s severity=%s %s"),
			*Event.Type, *Event.Metric, *Event.Value, *Event.Threshold, *Event.Severity, *Event.Note);

		if (Csv->IsActive())
		{
			Csv->AddEvent(Event);
		}
	}
}

void UNibsPerfSubsystem::SetHudVisible(bool bVisible)
{
	if (bHudVisible == bVisible)
	{
		return;
	}
	bHudVisible = bVisible;
	CVarNibsPerfHud.AsVariable()->Set(bVisible ? 1 : 0, ECVF_SetByCode);

	// 唤起即开一段新会话，收起即收尾写 summary（bRecordOnlyWhenHudVisible 下即"按需记录"）
	if (bVisible)
	{
		StartRecording();
		PushProbeInput();
	}
	else
	{
		PopProbeInput();
		bProbeMode = false;
		bGripWasDown = false;
		RestoreMarkedMaterials();
		InspectInfo = FNibsPerfInspectInfo();
		StopRecording();
	}

	EnsurePanelActor();
}

void UNibsPerfSubsystem::StartRecording()
{
	if (bRecording)
	{
		return;
	}

	bRecording = true;
	CsvAccum = 0.f;
	ActiveCsvLevel.Reset();

	if (Sampler)
	{
		if (UWorld* World = GetTickableGameObjectWorld())
		{
			if (World->IsGameWorld())
			{
				Sampler->Reset(World);
			}
		}
	}

	UE_LOG(LogNibsPerf, Log, TEXT("Recording started"));
}

void UNibsPerfSubsystem::StopRecording()
{
	if (!bRecording)
	{
		return;
	}

	bRecording = false;

	if (Csv && Csv->IsActive() && Sampler)
	{
		Csv->End(Sampler->GetSnapshot());
		LogSummaryLine();
	}
	ActiveCsvLevel.Reset();

	UE_LOG(LogNibsPerf, Log, TEXT("Recording stopped"));
}

void UNibsPerfSubsystem::LogSummaryLine()
{
	if (!Sampler)
	{
		return;
	}

	const FNibsPerfSnapshot& S = Sampler->GetSnapshot();

	// adb pull 不通时的兜底：结论压成一行，logcat 可直接捞
	UE_LOG(LogNibsPerf, Log,
		TEXT("SUMMARY_ONE_LINE level=%s verdict=%s fps=%.1f p95=%.2f dc=%d tris_k=%.1f tex_mb=%.1f over=%.2f skylight=%d cfg_mismatch=%d frames=%d dur_s=%.1f veto=%s"),
		*S.LevelName, VerdictText(S.Verdict), S.Fps, S.P95, S.DrawCallsTotal, S.TrisSubmittedK,
		S.TextureMB, S.OverBudgetPct, S.bSkyLight ? 1 : 0, S.ConfigMismatch, S.FrameCount, S.DurationSec,
		*S.VetoReason);
}

void UNibsPerfSubsystem::ToggleRecording()
{
	if (bRecording)
	{
		StopRecording();
	}
	else
	{
		// 只开记录，不改变面板显隐；面板只能由 ToggleInputKeys（左手 X）唤起
		StartRecording();
	}
}

float UNibsPerfSubsystem::GetRecordedSeconds() const
{
	return (bRecording && Sampler) ? Sampler->GetSnapshot().DurationSec : 0.f;
}

void UNibsPerfSubsystem::UpdateRecordInput(APlayerController* PC)
{
	for (const FString& KeyName : UNibsPerfSettings::Get().RecordInputKeys)
	{
		const FKey Key(*KeyName);
		if (Key.IsValid() && PC->WasInputKeyJustPressed(Key))
		{
			ToggleRecording();
			UE_LOG(LogNibsPerf, Log, TEXT("Recording toggled by key %s -> %d"), *KeyName, bRecording ? 1 : 0);
			break;
		}
	}
}

void UNibsPerfSubsystem::UpdateProbeInput(APlayerController* PC)
{
	if (!bHudVisible || !bProbeMode)
	{
		bGripWasDown = false;
		return;
	}
	UpdateProbeGrip(PC);
}

void UNibsPerfSubsystem::UpdateProbeGrip(APlayerController* PC)
{
	// 只观察右手抓握，不消费按键，玩法抓取照常进行
	const bool bGripDown =
		PC->IsInputKeyDown(EKeys::OculusTouch_Right_Grip_Click) ||
		PC->GetInputAnalogKeyState(EKeys::OculusTouch_Right_Grip_Axis) > 0.6f;

	if (bGripDown && !bGripWasDown)
	{
		TraceAndMarkFromRightHand(PC);
	}
	bGripWasDown = bGripDown;
}

void UNibsPerfSubsystem::PushProbeInput()
{
	if (ProbeInputComponent)
	{
		return;
	}

	UWorld* World = GetTickableGameObjectWorld();
	APlayerController* PC = World ? World->GetFirstPlayerController() : nullptr;
	if (!PC)
	{
		return;
	}

	ProbeInputComponent = NewObject<UInputComponent>(PC, TEXT("NibsPerfProbeInput"));
	ProbeInputComponent->RegisterComponent();

	for (const FString& KeyName : UNibsPerfSettings::Get().ProbeInputKeys)
	{
		const FKey Key(*KeyName);
		if (!Key.IsValid())
		{
			continue;
		}
		FInputKeyBinding& Binding = ProbeInputComponent->BindKey(
			Key, IE_Pressed, this, &UNibsPerfSubsystem::OnProbeKeyPressed);
		Binding.bConsumeInput = true;
	}

	PC->PushInputComponent(ProbeInputComponent);
	UE_LOG(LogNibsPerf, Log, TEXT("Probe input pushed"));
}

void UNibsPerfSubsystem::PopProbeInput()
{
	if (!ProbeInputComponent)
	{
		return;
	}

	if (UWorld* World = GetTickableGameObjectWorld())
	{
		if (APlayerController* PC = World->GetFirstPlayerController())
		{
			PC->PopInputComponent(ProbeInputComponent);
		}
	}

	ProbeInputComponent->DestroyComponent();
	ProbeInputComponent = nullptr;
	UE_LOG(LogNibsPerf, Log, TEXT("Probe input popped"));
}

void UNibsPerfSubsystem::OnProbeKeyPressed()
{
	if (!bHudVisible)
	{
		return;
	}

	if (!bProbeMode)
	{
		bProbeMode = true;
		bGripWasDown = false;
		PageBeforeProbe = (Page == ENibsPerfPage::Inspect) ? ENibsPerfPage::Overview : Page;
		InspectInfo = FNibsPerfInspectInfo();
		Page = ENibsPerfPage::Inspect;
		UE_LOG(LogNibsPerf, Log, TEXT("Probe mode ON"));
	}
	else
	{
		bProbeMode = false;
		bGripWasDown = false;
		RestoreMarkedMaterials();
		Page = (PageBeforeProbe == ENibsPerfPage::Inspect) ? ENibsPerfPage::Overview : PageBeforeProbe;
		UE_LOG(LogNibsPerf, Log, TEXT("Probe mode OFF"));
	}
}

bool UNibsPerfSubsystem::GetRightHandPose(APlayerController* PC, FVector& OutLocation, FRotator& OutRotation) const
{
	APawn* Pawn = PC ? PC->GetPawn() : nullptr;
	if (Pawn)
	{
		TArray<UMotionControllerComponent*> Hands;
		Pawn->GetComponents(Hands);

		UMotionControllerComponent* BestHand = nullptr;
		int32 BestScore = 0;
		for (UMotionControllerComponent* Hand : Hands)
		{
			if (!Hand)
			{
				continue;
			}
			const FString Source = Hand->MotionSource.ToString();
			int32 Score = 0;
			if (Source.Equals(TEXT("Right"), ESearchCase::IgnoreCase))
			{
				Score = 2;
			}
			else if (Source.Contains(TEXT("Right"), ESearchCase::IgnoreCase))
			{
				Score = 1;
			}
			if (Score > BestScore)
			{
				BestScore = Score;
				BestHand = Hand;
			}
		}

		if (BestHand)
		{
			OutLocation = BestHand->GetComponentLocation();
			OutRotation = BestHand->GetComponentRotation();
			return true;
		}
	}

	// 找不到右手组件时退回头显视线，保证探针仍可用
	if (PC && PC->PlayerCameraManager)
	{
		OutLocation = PC->PlayerCameraManager->GetCameraLocation();
		OutRotation = PC->PlayerCameraManager->GetCameraRotation();
		return true;
	}
	return false;
}

namespace
{
	UObject* FindHandLaserComponent(AActor* Actor)
	{
		if (!Actor)
		{
			return nullptr;
		}

		TArray<UActorComponent*> Components;
		Actor->GetComponents(Components);
		for (UActorComponent* Component : Components)
		{
			if (Component && Component->GetClass()->GetName().Contains(TEXT("MComp_Hand_Laser")))
			{
				return Component;
			}
		}
		for (UActorComponent* Component : Components)
		{
			if (Component && Component->GetClass()->GetName().Contains(TEXT("MComp_Laser")))
			{
				return Component;
			}
		}
		return nullptr;
	}

	bool ReadObjectPropertyValue(UObject* Object, const TCHAR* PropertyName, UObject*& OutValue)
	{
		if (!Object)
		{
			return false;
		}

		FProperty* Property = Object->GetClass()->FindPropertyByName(FName(PropertyName));
		if (FObjectPropertyBase* ObjectProperty = CastField<FObjectPropertyBase>(Property))
		{
			OutValue = ObjectProperty->GetObjectPropertyValue(ObjectProperty->ContainerPtrToValuePtr<void>(Object));
			return OutValue != nullptr;
		}
		return false;
	}

	bool ReadVectorPropertyValue(UObject* Object, const TCHAR* PropertyName, FVector& OutValue)
	{
		if (!Object)
		{
			return false;
		}

		FProperty* Property = Object->GetClass()->FindPropertyByName(FName(PropertyName));
		if (FStructProperty* StructProperty = CastField<FStructProperty>(Property))
		{
			if (StructProperty->Struct && StructProperty->Struct->GetFName() == FName(TEXT("Vector")))
			{
				OutValue = *StructProperty->ContainerPtrToValuePtr<FVector>(Object);
				return true;
			}
		}
		return false;
	}

	UPrimitiveComponent* PickComponentForActor(AActor* Actor, const FVector& Point)
	{
		if (!Actor)
		{
			return nullptr;
		}

		TArray<UPrimitiveComponent*> Components;
		Actor->GetComponents(Components);
		UPrimitiveComponent* Best = nullptr;
		float BestDistance = TNumericLimits<float>::Max();
		for (UPrimitiveComponent* Component : Components)
		{
			if (!Component || Component->bHiddenInGame || !Component->IsVisible())
			{
				continue;
			}
			const float Distance = Component->Bounds.GetBox().ComputeSquaredDistanceToPoint(Point);
			if (!Best || Distance < BestDistance)
			{
				Best = Component;
				BestDistance = Distance;
			}
		}
		return Best;
	}
}

UPrimitiveComponent* UNibsPerfSubsystem::ResolveVisibleLaserTarget(APlayerController* PC, int32& OutMaterialIndex, FVector& OutHitPoint, FString& OutSource)
{
	OutMaterialIndex = 0;
	OutSource.Reset();

	APawn* Pawn = PC ? PC->GetPawn() : nullptr;
	if (!Pawn)
	{
		return nullptr;
	}

	TArray<AActor*> CandidateActors;
	CandidateActors.Add(Pawn);
	TArray<AActor*> AttachedActors;
	Pawn->GetAttachedActors(AttachedActors, true);
	CandidateActors.Append(AttachedActors);

	FVector RightHandLocation = FVector::ZeroVector;
	FRotator RightHandRotation = FRotator::ZeroRotator;
	const bool bHasRightHand = GetRightHandPose(PC, RightHandLocation, RightHandRotation);

	UActorComponent* BestLaser = nullptr;
	float BestDistance = TNumericLimits<float>::Max();
	for (AActor* Actor : CandidateActors)
	{
		UActorComponent* Laser = Cast<UActorComponent>(FindHandLaserComponent(Actor));
		if (!Laser)
		{
			continue;
		}
		const float Distance = bHasRightHand
			? FVector::Dist(Actor->GetActorLocation(), RightHandLocation)
			: 0.f;
		if (!BestLaser || Distance < BestDistance)
		{
			BestLaser = Laser;
			BestDistance = Distance;
		}
	}
	if (!BestLaser)
	{
		return nullptr;
	}

	FVector Destination = FVector::ZeroVector;
	if (!ReadVectorPropertyValue(BestLaser, TEXT("LaserDestinationLocation"), Destination))
	{
		UObject* LaserEndObject = nullptr;
		if (ReadObjectPropertyValue(BestLaser, TEXT("LaserEnd"), LaserEndObject))
		{
			if (USceneComponent* LaserEnd = Cast<USceneComponent>(LaserEndObject))
			{
				Destination = LaserEnd->GetComponentLocation();
			}
		}
	}
	if (Destination.IsNearlyZero())
	{
		return nullptr;
	}

	FVector Start = RightHandLocation;
	if (USceneComponent* LaserScene = Cast<USceneComponent>(BestLaser))
	{
		Start = LaserScene->GetComponentLocation();
	}
	else if (AActor* Owner = BestLaser->GetOwner())
	{
		Start = Owner->GetActorLocation();
	}

	UObject* TargetObject = nullptr;
	if (!ReadObjectPropertyValue(BestLaser, TEXT("Debug_TracedSelectedActor"), TargetObject))
	{
		ReadObjectPropertyValue(BestLaser, TEXT("HitObjectHandle"), TargetObject);
	}

	UPrimitiveComponent* TargetComponent = Cast<UPrimitiveComponent>(TargetObject);
	AActor* TargetActor = Cast<AActor>(TargetObject);

	FCollisionQueryParams Params(TEXT("NibsPerfLaserProbe"), false);
	Params.AddIgnoredActor(Pawn);
	if (AActor* LaserOwner = BestLaser->GetOwner())
	{
		Params.AddIgnoredActor(LaserOwner);
	}
	if (PanelActor)
	{
		Params.AddIgnoredActor(PanelActor);
	}

	const FVector Direction = (Destination - Start).GetSafeNormal();
	if (!TargetComponent && !Direction.IsNearlyZero())
	{
		FHitResult Hit;
		GetWorld()->LineTraceSingleByChannel(Hit,
			Start + Direction * 10.f,
			Start + Direction * (FVector::Dist(Start, Destination) + 25.f),
			ECC_Visibility, Params);
		TargetComponent = Hit.GetComponent();
		OutMaterialIndex = (Hit.Item >= 0) ? Hit.Item : 0;
		if (!TargetComponent && TargetActor)
		{
			TargetComponent = PickComponentForActor(TargetActor, Destination);
		}
	}
	else if (TargetActor)
	{
		TargetComponent = PickComponentForActor(TargetActor, Destination);
	}

	if (!TargetComponent || TargetComponent->bHiddenInGame || !TargetComponent->IsVisible())
	{
		return nullptr;
	}
	if (PanelActor && TargetComponent->GetOwner() == PanelActor)
	{
		return nullptr;
	}
	if (TargetComponent->GetOwner() == Pawn)
	{
		return nullptr;
	}

	OutHitPoint = Destination;
	OutSource = FString::Printf(TEXT("laser:%s"), *BestLaser->GetClass()->GetName().Left(20));
	return TargetComponent;
}

void UNibsPerfSubsystem::ApplyProbeTarget(APlayerController* PC, UPrimitiveComponent* Component, int32 MaterialIndex, const FVector& HitPoint, const FString& Source)
{
	if (!PC || !Component)
	{
		return;
	}

	InspectInfo.bHasTarget = true;
	InspectInfo.ActorName = Component->GetOwner() ? Component->GetOwner()->GetActorNameOrLabel().Left(28) : TEXT("Unknown");
	InspectInfo.ComponentName = Component->GetName().Left(28);

	if (UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(Component))
	{
		if (const UStaticMesh* Mesh = StaticMeshComponent->GetStaticMesh())
		{
			InspectInfo.MeshInfo = FString::Printf(TEXT("%s  LOD%d  %dK"),
				*Mesh->GetName().Left(22), Mesh->GetNumLODs(), Mesh->GetNumTriangles(0) / 1000);
		}
	}
	else if (USkeletalMeshComponent* SkeletalMeshComponent = Cast<USkeletalMeshComponent>(Component))
	{
		const USkeletalMesh* Mesh = SkeletalMeshComponent->GetSkeletalMeshAsset();
		InspectInfo.MeshInfo = FString::Printf(TEXT("%s  Skeletal"),
			Mesh ? *Mesh->GetName().Left(22) : *SkeletalMeshComponent->GetName().Left(22));
	}
	else
	{
		InspectInfo.MeshInfo = Component->GetClass()->GetName().Left(28);
	}

	const int32 NumMaterials = Component->GetNumMaterials();
	const int32 MatIndex = (MaterialIndex >= 0 && MaterialIndex < NumMaterials) ? MaterialIndex : 0;
	UMaterialInterface* Material = NumMaterials > 0 ? Component->GetMaterial(MatIndex) : nullptr;
	InspectInfo.MaterialName = Material ? Material->GetName().Left(28) : TEXT("-");

	if (const UMaterial* Base = Material ? Material->GetBaseMaterial() : nullptr)
	{
		const TCHAR* BlendText = TEXT("?");
		switch (Base->GetBlendMode())
		{
		case BLEND_Opaque: BlendText = TEXT("Opaque"); break;
		case BLEND_Masked: BlendText = TEXT("Masked"); break;
		case BLEND_Translucent: BlendText = TEXT("Translucent"); break;
		case BLEND_Additive: BlendText = TEXT("Additive"); break;
		case BLEND_Modulate: BlendText = TEXT("Modulate"); break;
		case BLEND_AlphaComposite: BlendText = TEXT("AlphaComposite"); break;
		case BLEND_AlphaHoldout: BlendText = TEXT("AlphaHoldout"); break;
		default: break;
		}
		InspectInfo.MaterialInfo = FString::Printf(TEXT("%s  %s%s"),
			BlendText,
			Base->GetShadingModels().HasShadingModel(MSM_Unlit) ? TEXT("Unlit") : TEXT("Lit"),
			Base->IsTwoSided() ? TEXT("  2S") : TEXT(""));
	}
	else
	{
		InspectInfo.MaterialInfo = TEXT("-");
	}

	const FBoxSphereBounds Bounds = Component->Bounds;
	const FVector Extent = Bounds.BoxExtent;
	int32 ViewportX = 0, ViewportY = 0;
	PC->GetViewportSize(ViewportX, ViewportY);
	float MinX = 0.f, MinY = 0.f, MaxX = 0.f, MaxY = 0.f;
	int32 ValidCorners = 0;
	for (int32 Index = 0; Index < 8; ++Index)
	{
		const FVector Corner = Bounds.Origin + FVector(
			(Index & 1) ? Extent.X : -Extent.X,
			(Index & 2) ? Extent.Y : -Extent.Y,
			(Index & 4) ? Extent.Z : -Extent.Z);
		FVector2D Screen;
		if (!PC->ProjectWorldLocationToScreen(Corner, Screen, true))
		{
			continue;
		}
		if (ValidCorners == 0)
		{
			MinX = MaxX = Screen.X;
			MinY = MaxY = Screen.Y;
		}
		else
		{
			MinX = FMath::Min(MinX, static_cast<float>(Screen.X));
			MaxX = FMath::Max(MaxX, static_cast<float>(Screen.X));
			MinY = FMath::Min(MinY, static_cast<float>(Screen.Y));
			MaxY = FMath::Max(MaxY, static_cast<float>(Screen.Y));
		}
		++ValidCorners;
	}
	if (ValidCorners > 0 && ViewportX > 0 && ViewportY > 0)
	{
		const float Area = FMath::Max(0.f, MaxX - MinX) * FMath::Max(0.f, MaxY - MinY);
		InspectInfo.Coverage = FString::Printf(TEXT("%.1f %%"),
			FMath::Clamp(Area / (ViewportX * ViewportY) * 100.f, 0.f, 100.f));
	}
	else
	{
		InspectInfo.Coverage = TEXT("-");
	}

	if (MarkedMaterials.Contains(TWeakObjectPtr<UPrimitiveComponent>(Component)))
	{
		InspectInfo.LastResult = TEXT("already marked");
	}
	else
	{
		const UNibsPerfSettings& Settings = UNibsPerfSettings::Get();
		if (!ProbeMaterial)
		{
			ProbeMaterial = LoadObject<UMaterialInterface>(nullptr, *Settings.ProbeMaterialPath);
		}
		if (!ProbeMaterial)
		{
			InspectInfo.LastResult = TEXT("purple material missing");
			UE_LOG(LogNibsPerf, Warning, TEXT("Probe material not found: %s"), *Settings.ProbeMaterialPath);
			return;
		}

		TArray<UMaterialInterface*> Previous;
		Previous.Reserve(NumMaterials);
		for (int32 Index = 0; Index < NumMaterials; ++Index)
		{
			UMaterialInterface* Original = Component->GetMaterial(Index);
			Previous.Add(Original);
			if (Original)
			{
				OriginalMaterialRefs.Add(Original);
			}
		}
		MarkedMaterials.Add(Component, MoveTemp(Previous));
		for (int32 Index = 0; Index < NumMaterials; ++Index)
		{
			Component->SetMaterial(Index, ProbeMaterial);
		}
		InspectInfo.LastResult = TEXT("marked");
	}

	InspectInfo.MarkedCount = MarkedMaterials.Num();
	UE_LOG(LogNibsPerf, Log, TEXT("PROBE hit actor=%s comp=%s mat=%s result=%s source=%s point=%s"),
		*InspectInfo.ActorName, *InspectInfo.ComponentName, *InspectInfo.MaterialName,
		*InspectInfo.LastResult, *Source, *HitPoint.ToString());
}

void UNibsPerfSubsystem::TraceAndMarkFromRightHand(APlayerController* PC)
{
	if (!PC)
	{
		return;
	}

	InspectInfo = FNibsPerfInspectInfo();
	InspectInfo.MarkedCount = MarkedMaterials.Num();

	FString Source;
	int32 MaterialIndex = 0;
	FVector HitPoint = FVector::ZeroVector;
	if (UPrimitiveComponent* LaserComponent = ResolveVisibleLaserTarget(PC, MaterialIndex, HitPoint, Source))
	{
		ApplyProbeTarget(PC, LaserComponent, MaterialIndex, HitPoint, Source);
		return;
	}

	TraceAndMarkWithOwnRay(PC);
}

void UNibsPerfSubsystem::TraceAndMarkWithOwnRay(APlayerController* PC)
{
	const UNibsPerfSettings& Settings = UNibsPerfSettings::Get();

	FVector Start = FVector::ZeroVector;
	FRotator Rotation = FRotator::ZeroRotator;
	if (!GetRightHandPose(PC, Start, Rotation))
	{
		return;
	}

	// 从掌心前移一点，避免射线起点落在手部模型/碰撞里
	const FVector Direction = Rotation.Vector();
	Start += Direction * 10.f;
	const FVector End = Start + Direction * FMath::Max(1000.f, Settings.ProbeTraceDistanceCm);

	FCollisionQueryParams Params(TEXT("NibsPerfProbe"), false);
	if (APawn* Pawn = PC->GetPawn())
	{
		Params.AddIgnoredActor(Pawn);
	}
	if (PanelActor)
	{
		Params.AddIgnoredActor(PanelActor);
	}

	FHitResult Hit;
	const bool bHit = GetWorld()->LineTraceSingleByChannel(Hit, Start, End, ECC_Visibility, Params);

	InspectInfo = FNibsPerfInspectInfo();
	InspectInfo.MarkedCount = MarkedMaterials.Num();

#if ENABLE_DRAW_DEBUG
	DrawDebugLine(GetWorld(), Start, bHit ? Hit.ImpactPoint : End,
		FColor(140, 0, 255), false, 2.f, 0, 2.f);
#endif

	if (!bHit)
	{
		InspectInfo.LastResult = TEXT("none");
		UE_LOG(LogNibsPerf, Log, TEXT("PROBE none"));
		return;
	}

	UPrimitiveComponent* Comp = Hit.GetComponent();
	if (!Comp || Comp->bHiddenInGame || !Comp->IsVisible())
	{
		InspectInfo.LastResult = TEXT("none (hidden)");
		UE_LOG(LogNibsPerf, Log, TEXT("PROBE none (hidden hit)"));
		return;
	}

	InspectInfo.bHasTarget = true;
	InspectInfo.ActorName = Hit.GetActor() ? Hit.GetActor()->GetActorNameOrLabel().Left(28) : TEXT("Unknown");
	InspectInfo.ComponentName = Comp->GetName().Left(28);

	if (UStaticMeshComponent* SM = Cast<UStaticMeshComponent>(Comp))
	{
		if (const UStaticMesh* Mesh = SM->GetStaticMesh())
		{
			InspectInfo.MeshInfo = FString::Printf(TEXT("%s  LOD%d  %dK"),
				*Mesh->GetName().Left(22), Mesh->GetNumLODs(), Mesh->GetNumTriangles(0) / 1000);
		}
	}
	else if (USkeletalMeshComponent* SK = Cast<USkeletalMeshComponent>(Comp))
	{
		const USkeletalMesh* Mesh = SK->GetSkeletalMeshAsset();
		InspectInfo.MeshInfo = FString::Printf(TEXT("%s  Skeletal"),
			Mesh ? *Mesh->GetName().Left(22) : *SK->GetName().Left(22));
	}
	else
	{
		InspectInfo.MeshInfo = Comp->GetClass()->GetName().Left(28);
	}

	const int32 NumMaterials = Comp->GetNumMaterials();
	const int32 MatIndex = (Hit.Item >= 0 && Hit.Item < NumMaterials) ? Hit.Item : 0;
	UMaterialInterface* Material = NumMaterials > 0 ? Comp->GetMaterial(MatIndex) : nullptr;
	InspectInfo.MaterialName = Material ? Material->GetName().Left(28) : TEXT("-");

	if (const UMaterial* Base = Material ? Material->GetBaseMaterial() : nullptr)
	{
		const TCHAR* BlendText = TEXT("?");
		switch (Base->GetBlendMode())
		{
		case BLEND_Opaque: BlendText = TEXT("Opaque"); break;
		case BLEND_Masked: BlendText = TEXT("Masked"); break;
		case BLEND_Translucent: BlendText = TEXT("Translucent"); break;
		case BLEND_Additive: BlendText = TEXT("Additive"); break;
		case BLEND_Modulate: BlendText = TEXT("Modulate"); break;
		case BLEND_AlphaComposite: BlendText = TEXT("AlphaComposite"); break;
		case BLEND_AlphaHoldout: BlendText = TEXT("AlphaHoldout"); break;
		default: break;
		}
		InspectInfo.MaterialInfo = FString::Printf(TEXT("%s  %s%s"),
			BlendText,
			Base->GetShadingModels().HasShadingModel(MSM_Unlit) ? TEXT("Unlit") : TEXT("Lit"),
			Base->IsTwoSided() ? TEXT("  2S") : TEXT(""));
	}
	else
	{
		InspectInfo.MaterialInfo = TEXT("-");
	}

	// 包围盒 8 角投影，估算屏幕覆盖率
	const FBoxSphereBounds Bounds = Comp->Bounds;
	const FVector Extent = Bounds.BoxExtent;
	int32 ViewportX = 0, ViewportY = 0;
	PC->GetViewportSize(ViewportX, ViewportY);
	float MinX = 0.f, MinY = 0.f, MaxX = 0.f, MaxY = 0.f;
	int32 ValidCorners = 0;
	for (int32 Index = 0; Index < 8; ++Index)
	{
		const FVector Corner = Bounds.Origin + FVector(
			(Index & 1) ? Extent.X : -Extent.X,
			(Index & 2) ? Extent.Y : -Extent.Y,
			(Index & 4) ? Extent.Z : -Extent.Z);
		FVector2D Screen;
		if (!PC->ProjectWorldLocationToScreen(Corner, Screen, true))
		{
			continue;
		}
		if (ValidCorners == 0)
		{
			MinX = MaxX = Screen.X;
			MinY = MaxY = Screen.Y;
		}
		else
		{
			MinX = FMath::Min(MinX, static_cast<float>(Screen.X));
			MaxX = FMath::Max(MaxX, static_cast<float>(Screen.X));
			MinY = FMath::Min(MinY, static_cast<float>(Screen.Y));
			MaxY = FMath::Max(MaxY, static_cast<float>(Screen.Y));
		}
		++ValidCorners;
	}
	if (ValidCorners > 0 && ViewportX > 0 && ViewportY > 0)
	{
		const float Area = FMath::Max(0.f, MaxX - MinX) * FMath::Max(0.f, MaxY - MinY);
		InspectInfo.Coverage = FString::Printf(TEXT("%.1f %%"),
			FMath::Clamp(Area / (ViewportX * ViewportY) * 100.f, 0.f, 100.f));
	}
	else
	{
		InspectInfo.Coverage = TEXT("-");
	}

	// 全部材质槽替换为紫色 Unlit，并记录原材质
	if (MarkedMaterials.Contains(TWeakObjectPtr<UPrimitiveComponent>(Comp)))
	{
		InspectInfo.LastResult = TEXT("already marked");
	}
	else
	{
		if (!ProbeMaterial)
		{
			ProbeMaterial = LoadObject<UMaterialInterface>(nullptr, *Settings.ProbeMaterialPath);
		}
		if (!ProbeMaterial)
		{
			InspectInfo.LastResult = TEXT("purple material missing");
			UE_LOG(LogNibsPerf, Warning, TEXT("Probe material not found: %s"), *Settings.ProbeMaterialPath);
			return;
		}

		TArray<UMaterialInterface*> Previous;
		Previous.Reserve(NumMaterials);
		for (int32 Index = 0; Index < NumMaterials; ++Index)
		{
			UMaterialInterface* Original = Comp->GetMaterial(Index);
			Previous.Add(Original);
			if (Original)
			{
				OriginalMaterialRefs.Add(Original);
			}
		}
		MarkedMaterials.Add(Comp, MoveTemp(Previous));
		for (int32 Index = 0; Index < NumMaterials; ++Index)
		{
			Comp->SetMaterial(Index, ProbeMaterial);
		}
		InspectInfo.LastResult = TEXT("marked");
	}

	InspectInfo.MarkedCount = MarkedMaterials.Num();
	UE_LOG(LogNibsPerf, Log, TEXT("PROBE hit actor=%s comp=%s mat=%s result=%s"),
		*InspectInfo.ActorName, *InspectInfo.ComponentName, *InspectInfo.MaterialName, *InspectInfo.LastResult);
}

void UNibsPerfSubsystem::RestoreMarkedMaterials()
{
	for (const TPair<TWeakObjectPtr<UPrimitiveComponent>, TArray<UMaterialInterface*>>& Pair : MarkedMaterials)
	{
		UPrimitiveComponent* Comp = Pair.Key.Get();
		if (!Comp)
		{
			continue;
		}
		const int32 Count = FMath::Min(Pair.Value.Num(), Comp->GetNumMaterials());
		for (int32 Index = 0; Index < Count; ++Index)
		{
			Comp->SetMaterial(Index, Pair.Value[Index]);
		}
	}
	MarkedMaterials.Reset();
	OriginalMaterialRefs.Reset();
	InspectInfo.MarkedCount = 0;
}

void UNibsPerfSubsystem::ToggleHud()
{
	SetHudVisible(!bHudVisible);
}

void UNibsPerfSubsystem::CyclePage(int32 Delta)
{
	const int32 Count = static_cast<int32>(ENibsPerfPage::Inspect) + 1;
	int32 Next = (static_cast<int32>(Page) + Delta) % Count;
	if (Next < 0)
	{
		Next += Count;
	}
	SetPage(static_cast<ENibsPerfPage>(Next));
}

void UNibsPerfSubsystem::SetPage(ENibsPerfPage InPage)
{
	// 离开探针页即退出探针模式并还原所有被标记的材质
	if (bProbeMode && InPage != ENibsPerfPage::Inspect)
	{
		bProbeMode = false;
		bGripWasDown = false;
		RestoreMarkedMaterials();
	}
	Page = InPage;
}

const FNibsPerfSnapshot& UNibsPerfSubsystem::GetSnapshot() const
{
	static const FNibsPerfSnapshot Empty;
	return Sampler ? Sampler->GetSnapshot() : Empty;
}

const FNibsPerfThresholds& UNibsPerfSubsystem::GetThresholds() const
{
	static const FNibsPerfThresholds Default;
	return Sampler ? Sampler->GetThresholds() : Default;
}

FString UNibsPerfSubsystem::GetLogDirectory() const
{
	return Csv ? Csv->GetDirectory() : FString();
}

void UNibsPerfSubsystem::LogSnapshot() const
{
	if (!Sampler)
	{
		UE_LOG(LogNibsPerf, Warning, TEXT("SNAPSHOT unavailable: sampler not initialized"));
		return;
	}

	const FNibsPerfSnapshot& S = Sampler->GetSnapshot();
	const FNibsPerfThresholds& T = Sampler->GetThresholds();

	UE_LOG(LogNibsPerf, Warning, TEXT("SNAPSHOT level=%s build=%s device=%s session=%s frames=%d dur=%.1fs"),
		*S.LevelName, *S.BuildVersion, *S.DeviceName, *S.SessionId, S.FrameCount, S.DurationSec);
	UE_LOG(LogNibsPerf, Warning,
		TEXT("SNAPSHOT fps=%.1f frame=%.2f p50=%.2f p95=%.2f p99=%.2f cpu=%.2f gpu=%.2f over=%.2f%% target=%.0f p50<=%.1f p95<=%.1f p99<=%.1f"),
		S.Fps, S.FrameMs, S.P50, S.P95, S.P99, S.CpuMs, S.GpuMs, S.OverBudgetPct,
		T.TargetFps, T.P50Accept, T.P95Accept, T.P99Accept);
	UE_LOG(LogNibsPerf, Warning,
		TEXT("SNAPSHOT dc=%d tris=%.1fK texture=%.1fMB texcount=%d gc=%.0fMB skylight=%d config=%d/%d verdict=%s veto=%s"),
		S.DrawCallsTotal, S.TrisSubmittedK, S.TextureMB, S.TextureCount, S.GCMB,
		S.bSkyLight ? 1 : 0, S.ConfigChecked - S.ConfigMismatch, S.ConfigChecked,
		VerdictText(S.Verdict), *S.VetoReason);

	for (const FString& Issue : S.ConfigIssues)
	{
		UE_LOG(LogNibsPerf, Warning, TEXT("SNAPSHOT config_issue: %s"), *Issue);
	}

	UE_LOG(LogNibsPerf, Warning, TEXT("SNAPSHOT logdir=%s"), *GetLogDirectory());
}

void UNibsPerfSubsystem::DumpTextures(const TArray<FString>& Args) const
{
	struct FTextureRow
	{
		FString PackageName;
		FString TextureName;
		int64 Bytes = 0;
		int32 ResidentMips = 0;
		int32 NumMips = 0;
		bool bNeverStream = false;
	};

	TArray<FTextureRow> Rows;
	int64 TotalBytes = 0;
	for (TObjectIterator<UTexture2D> It; It; ++It)
	{
		UTexture2D* Texture = *It;
		if (!IsValid(Texture) || !Texture->GetResource() || Texture->HasAnyFlags(RF_Transient))
		{
			continue;
		}

		const FString PackageName = Texture->GetOutermost()->GetName();
		if (PackageName.StartsWith(TEXT("/Engine/Editor")) || PackageName.StartsWith(TEXT("/Engine/Transient")))
		{
			continue;
		}

		FTextureRow& Row = Rows.AddDefaulted_GetRef();
		Row.PackageName = PackageName;
		Row.TextureName = Texture->GetName();
		Row.Bytes = static_cast<int64>(Texture->GetResourceSizeBytes(EResourceSizeMode::EstimatedTotal));
		Row.ResidentMips = Texture->GetNumResidentMips();
		Row.NumMips = Texture->GetNumMips();
		Row.bNeverStream = Texture->NeverStream;
		TotalBytes += Row.Bytes;
	}

	Rows.Sort([](const FTextureRow& A, const FTextureRow& B) { return A.Bytes > B.Bytes; });

	FString Tag = Args.Num() > 0 && !Args[0].IsEmpty() ? Args[0] : TEXT("All");
	for (TCHAR& Char : Tag)
	{
		if (!FChar::IsAlnum(Char) && Char != TEXT('_') && Char != TEXT('-'))
		{
			Char = TEXT('_');
		}
	}

	const FString Directory = FPaths::Combine(FPaths::ProjectPersistentDownloadDir(), TEXT("NibsPerf"));
	const FString FilePath = FPaths::Combine(Directory,
		FString::Printf(TEXT("Textures_%s_%s.csv"), *FDateTime::Now().ToString(TEXT("%Y%m%d-%H%M%S")), *Tag));

	FString Output = TEXT("package,texture,size_mb,resident_mips,num_mips,never_stream\n");
	Output.Reserve(Output.Len() + Rows.Num() * 96);
	for (const FTextureRow& Row : Rows)
	{
		Output += FString::Printf(TEXT("%s,%s,%.2f,%d,%d,%d\n"),
			*Row.PackageName, *Row.TextureName, Row.Bytes / (1024.0 * 1024.0),
			Row.ResidentMips, Row.NumMips, Row.bNeverStream ? 1 : 0);
	}

	const bool bSaved = FFileHelper::SaveStringToFile(Output, *FilePath);
	UE_LOG(LogNibsPerf, Log, TEXT("DumpTextures tag=%s textures=%d total=%.1fMB saved=%d file=%s"),
		*Tag, Rows.Num(), TotalBytes / (1024.0 * 1024.0), bSaved ? 1 : 0, *FilePath);

	for (int32 Index = 0; Index < FMath::Min(15, Rows.Num()); ++Index)
	{
		const FTextureRow& Row = Rows[Index];
		UE_LOG(LogNibsPerf, Log, TEXT("DumpTextures top%d %.2fMB mips=%d/%d %s"),
			Index + 1, Row.Bytes / (1024.0 * 1024.0), Row.ResidentMips, Row.NumMips, *Row.PackageName);
	}
}
