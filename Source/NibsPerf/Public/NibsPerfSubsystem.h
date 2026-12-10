#pragma once

#include "CoreMinimal.h"
#include "Subsystems/GameInstanceSubsystem.h"
#include "Tickable.h"
#include "NibsPerfTypes.h"
#include "NibsPerfSubsystem.generated.h"

class APlayerController;
class UWorld;
class UInputComponent;
class UPrimitiveComponent;
class UMaterialInterface;
class IConsoleObject;
class FNibsPerfSampler;
class FNibsPerfCsvWriter;
class ANibsPerfPanelActor;

/**
 * 运行时性能功能的唯一入口：采样、判定、CSV 留档、面板显隐与切页。
 * 功能编号 F-02，随 APK 发布。
 */
UCLASS()
class NIBSPERF_API UNibsPerfSubsystem : public UGameInstanceSubsystem, public FTickableGameObject
{
	GENERATED_BODY()

public:
	virtual bool ShouldCreateSubsystem(UObject* Outer) const override;
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

	// FTickableGameObject
	virtual void Tick(float DeltaTime) override;
	virtual UWorld* GetTickableGameObjectWorld() const override;
	virtual TStatId GetStatId() const override;
	virtual ETickableTickType GetTickableTickType() const override { return ETickableTickType::Conditional; }
	virtual bool IsTickable() const override;

	static UNibsPerfSubsystem* Get(const UObject* WorldContextObject);

	void SetHudVisible(bool bVisible);
	void ToggleHud();
	bool IsHudVisible() const { return bHudVisible; }

	void CyclePage(int32 Delta);
	void SetPage(ENibsPerfPage InPage);
	ENibsPerfPage GetPage() const { return Page; }

	/** 探针模式是否开启（面板打开时按 Y 切换） */
	bool IsProbeMode() const { return bProbeMode; }
	const FNibsPerfInspectInfo& GetInspectInfo() const { return InspectInfo; }

	/** 记录开关：面板上的 REC 按钮与手柄键都走这里 */
	void StartRecording();
	void StopRecording();
	void ToggleRecording();
	bool IsRecording() const { return bRecording; }
	float GetRecordedSeconds() const;

	const FNibsPerfSnapshot& GetSnapshot() const;
	const FNibsPerfThresholds& GetThresholds() const;
	FString GetLogDirectory() const;

private:
	void UpdateToggleInput(APlayerController* PC, float DeltaTime);
	void UpdatePageInput(APlayerController* PC);
	void UpdateRecordInput(APlayerController* PC);
	void UpdateProbeInput(APlayerController* PC);
	/** 面板打开时把 Y 键压入输入栈，并消费掉，避免和玩法按键冲突 */
	void PushProbeInput();
	void PopProbeInput();
	void OnProbeKeyPressed();
	void UpdateProbeGrip(APlayerController* PC);
	void TraceAndMarkFromRightHand(APlayerController* PC);
	void TraceAndMarkWithOwnRay(APlayerController* PC);
	void RestoreMarkedMaterials();
	bool GetRightHandPose(APlayerController* PC, FVector& OutLocation, FRotator& OutRotation) const;
	/** 会话结束打一行结论，供 adb pull 不通时用 logcat 兜底 */
	void LogSummaryLine();
	void UpdateCsv(float DeltaTime);
	void EnsurePanelActor();
	void LogSnapshot() const;

	/** 复用场景里可见手部激光的命中结果，保证提示指针与选择一致 */
	UPrimitiveComponent* ResolveVisibleLaserTarget(APlayerController* PC, int32& OutMaterialIndex, FVector& OutHitPoint, FString& OutSource);
	/** 把命中的组件写入探针面板并替换为紫色材质 */
	void ApplyProbeTarget(APlayerController* PC, UPrimitiveComponent* Component, int32 MaterialIndex, const FVector& HitPoint, const FString& Source);
	/** 把当前所有已加载 Texture2D 的路径/尺寸/常驻 mip 导出为 CSV，参数作为文件名标签。 */
	void DumpTextures(const TArray<FString>& Args) const;

	FNibsPerfSampler* Sampler = nullptr;
	FNibsPerfCsvWriter* Csv = nullptr;
	IConsoleObject* DumpCommand = nullptr;
	IConsoleObject* DumpTexturesCommand = nullptr;

	UPROPERTY()
	TObjectPtr<ANibsPerfPanelActor> PanelActor;

	UPROPERTY()
	TObjectPtr<UInputComponent> ProbeInputComponent;

	UPROPERTY()
	TObjectPtr<UMaterialInterface> ProbeMaterial;

	/** 保存被替换前的原材质，防止运行时创建的 MID 被 GC */
	UPROPERTY()
	TArray<TObjectPtr<UMaterialInterface>> OriginalMaterialRefs;

	/** 组件 -> 原材质数组（按槽位顺序），用于面板关闭/退出时还原 */
	TMap<TWeakObjectPtr<UPrimitiveComponent>, TArray<UMaterialInterface*>> MarkedMaterials;

	FNibsPerfInspectInfo InspectInfo;
	bool bProbeMode = false;
	bool bGripWasDown = false;
	ENibsPerfPage PageBeforeProbe = ENibsPerfPage::Overview;

	bool bHudVisible = false;
	bool bRecording = false;
	bool bStickActive = false;
	ENibsPerfPage Page = ENibsPerfPage::Overview;

	float LongPressHeld = 0.f;
	bool bToggleKeyWasDown = false;
	float CsvAccum = 0.f;
	FString ActiveCsvLevel;
};