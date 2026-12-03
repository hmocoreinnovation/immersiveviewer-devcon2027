// ACC issues view (see the viewer's design spec, sections 4, 7 and 8).
//
// The data comes from the local issues feed (the Hermosillo Dashboard's scripts/acc-issues-feed.cjs, Start-IssuesFeed.cmd): it holds the
// Autodesk login, keeps the APS rate-limit budget and already places every pushpin in this level's coordinates (UE cm) from the
// models' georeference (the project's acc-issues.json). No Autodesk token or secret ever reaches the viewer: it polls
// http://127.0.0.1:47831/v1/issues with an ETag every few seconds while the mode is open, and reads the feed's last cache
// (<VIEWER_DIR>/IssuesCache/<project>/issues.json) when the feed is not running, saying "AS OF" its time.
//
// The mode owns the pad and the keys while open, as the walkthrough does (TickGamepad -> TickIssuesInput). Phase 0 lists this
// level's issues over the player's view with their pins; Cross flies the pawn's own camera (taken into world space as photo spots
// and the walkthrough take it) to the ACC viewpoint the issue was pinned from - a glide when the way is clear, a dip through black
// when the building is in between - and the issue's card opens (phase 2). Circle backs out one layer: the card
// (the camera glides home, CelestialCameraMove::ReturnHome), then the list.
#include "CelestialToolsSubsystem.h"
#include "CelestialAccClient.h"
#include "CelestialDualSense.h"
#include "LECGCVar.h"
#include "CelestialZoneData.h"

#include "Camera/CameraComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "EngineUtils.h"
#include "UObject/UObjectIterator.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialParameterCollection.h"
#include "Kismet/KismetMaterialLibrary.h"
#include "ProceduralMeshComponent.h"
#include "Camera/PlayerCameraManager.h"
#include "Dom/JsonObject.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "GameFramework/PawnMovementComponent.h"
#include "GameFramework/PlayerController.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "HttpModule.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

DEFINE_LOG_CATEGORY_STATIC(LogCelestialIssues, Log, All);

LECG_CVAR(FString, CVarIssuesXrayLook, TEXT("lecg.Issues.XrayLook"), TEXT("0.30 0.40 0.22 0.85"),
	TEXT("Issues x-ray clay (M_LECG_XrayClay): face opacity, edge opacity, flat-face opacity, brightness. 0.30 0.40 0.22 0.85 = the white overlay picked 2026-11-12 (0.16 read blueprint-blue, 0.42 washed the context out)"));
LECG_CVAR(FString, CVarIssuesXrayFocus, TEXT("lecg.Issues.XrayFocus"), TEXT("1 1.0 0.42 0.06"),
	TEXT("Issues x-ray: the issue's element - 1 solid colour drawn through every wall, 0 its own materials; then r g b"));
LECG_CVAR(FString, CVarIssuesXrayPaper, TEXT("lecg.Issues.XrayPaper"), TEXT("0.95 0.75"),
	TEXT("Issues x-ray (M_LECG_XrayInk): how far the surroundings fade to white paper, ink line strength"));
LECG_CVAR(FString, CVarIssuesBubbleLook, TEXT("lecg.Issues.BubbleLook"), TEXT("0.03 0.30 0.03 0.95"),
	TEXT("Issues bubble x-ray: the white acrylic every non-MEP element turns to inside the bubble (M_LECG_XrayClay as an overlay): face, edge, flat-face opacity, brightness"));
LECG_CVAR(FString, CVarIssuesBubble, TEXT("lecg.Issues.Bubble"), TEXT("0 1.0"),
	TEXT("Issues bubble x-ray: radius in cm (0 = from the issue's element: 1.6 x its size + 2 m, 4-15 m), skin brightness"));
LECG_CVAR(FString, CVarIssuesUrl, TEXT("lecg.Issues.Url"), TEXT("http://127.0.0.1:47831/v1/issues"),
	TEXT("ACC issues view: the local issues feed (the Dashboard's issues feed); never an Autodesk URL"));
LECG_CVAR(FString, CVarIssuesCache, TEXT("lecg.Issues.Cache"), TEXT("<VIEWER_DIR>/IssuesCache"),
	TEXT("ACC issues view: the feed's cache root (<project>/issues.json, <project>/media/*), read when the feed is not running"));
LECG_CVAR(FString, CVarIssuesFile, TEXT("lecg.Issues.File"), TEXT(""),
	TEXT("ACC issues view, tests: read the snapshot from this JSON file (media beside it in media/) instead of the feed"));
LECG_CVAR(float, CVarIssuesPoll, TEXT("lecg.Issues.PollSeconds"), 5.f,
	TEXT("ACC issues view: seconds between feed polls while the mode is open (an unchanged feed answers 304)"));

namespace CelestialCameraMove
{
	bool Settle(bool bStopFade);
	void ReturnHome(UCelestialToolsSubsystem* Owner, APlayerController* PC, UCameraComponent* Cam, const FTransform& Relative, bool bAbsLoc,
		bool bAbsRot, bool bControlRot, float HomeFov, float GlideSeconds, int32 ViewMode, bool bFromBlack);
}

namespace CelestialIssues
{
	using FRow = FCelestialToolsView::FIssueRow;

	struct FIssue
	{
		FRow Row;
		int32 DisplayId = 0;
		int32 Group = 1;               // 0 draft, 1 open, 2 in review, 3 closed (the filter's groups)
	};

	struct FFeed
	{
		TWeakObjectPtr<const UObject> Owner;
		TArray<FIssue> All;            // this level's issues, unfiltered, newest number first
		FString ETag, ProjectId, MediaDir, Level, Health, Source;
		FDateTime LastSuccessUtc;
		bool bHaveSuccess = false, bInFlight = false, bLoaded = false;
		double NextPollAt = 0.0, LastAnswerAt = 0.0, NextVisAt = 0.0;
		TSharedPtr<IHttpRequest, ESPMode::ThreadSafe> Request;
		FString SnapshotFor;
		uint32 ClientSerial = 0;       // the ACC client's snapshot last read (CelestialAccClient.cpp)
		uint64 OpenedFrame = 0;
		// the pawn camera, taken into world space while the mode flies it (given back by ReturnHome)
		TWeakObjectPtr<UCameraComponent> Cam;
		FTransform Relative = FTransform::Identity;
		bool bAbsLoc = false, bAbsRot = false, bControlRot = false, bTaken = false, bHidPawn = false;
		float CamFov = 90.f;
		// the flight: eased position, slerped rotation, eased lens; or a dip (1 fading out, 2 black, 3 fading in)
		FVector P0 = FVector::ZeroVector, P1 = FVector::ZeroVector;
		FQuat Q0 = FQuat::Identity, Q1 = FQuat::Identity;
		float Fov0 = 90.f, Fov1 = 90.f, U = 0.f, Seconds = 1.5f;
		int32 Dip = 0;
		float DipT = 0.f;
		// at the issue: orbit round the pin (yaw / pitch in degrees, distance in cm), started by the first stick, drag or zoom
		bool bOrbit = false;
		FVector OrbPivot = FVector::ZeroVector;
		float OrbYaw = 0.f, OrbPitch = 0.f, OrbDist = 600.f;
		float OrbDistGoal = 0.f;       // > 0: the distance eases there (entering the bubble from inside it)
		double OrbDriftUntil = 0.0;    // the bubble's opening drifts the camera round it until then (any stick, drag or zoom stops it)
		float OrbDriftSpeed = 0.f;     // deg/s at the start, easing to 0
		float OrbAnimDist0 = 0.f, OrbAnimDist1 = 0.f, OrbAnimPitch0 = 0.f, OrbAnimPitch1 = 0.f;   // the bubble's camera move (on its clock)
		float OrbAnimYaw0 = 0.f, OrbAnimYaw1 = 0.f;
		FVector OrbPivotGoal = FVector::ZeroVector;
	};

	FFeed& Feed(const UObject* Owner)
	{
		static FFeed State;
		if (State.Owner.Get() != Owner)
		{
			State = FFeed();
			State.Owner = Owner;
		}
		return State;
	}

	constexpr float DipOut = 0.25f, DipBlack = 0.12f, DipIn = 0.45f;

	int32 StatusGroup(const FString& S)
	{
		if (S == TEXT("draft")) return 0;
		if (S == TEXT("in_review") || S == TEXT("completed")) return 2;
		if (S == TEXT("closed")) return 3;
		return 1;     // open, pending, in_progress, in_dispute, not_approved (and any status ACC adds later)
	}

	FString StatusLabel(const FString& S)
	{
		if (S.IsEmpty()) return TEXT("No status");
		FString L = S.Replace(TEXT("_"), TEXT(" "));
		L[0] = FChar::ToUpper(L[0]);
		return L;
	}

	const TCHAR* FilterName(int32 F)
	{
		static const TCHAR* N[] = { TEXT("All"), TEXT("Open"), TEXT("In review"), TEXT("Closed") };
		return N[FMath::Clamp(F, 0, 3)];
	}

	bool InFilter(int32 Filter, int32 Group)
	{
		switch (Filter)
		{
		case 1: return Group <= 1;
		case 2: return Group == 2;
		case 3: return Group == 3;
		default: return true;
		}
	}

	FString Str(const TSharedPtr<FJsonObject>& O, const TCHAR* Key)
	{
		FString S;
		return O.IsValid() && O->TryGetStringField(Key, S) ? S : FString();
	}

	TSharedPtr<FJsonObject> Obj(const TSharedPtr<FJsonObject>& O, const TCHAR* Key)
	{
		const TSharedPtr<FJsonObject>* Out = nullptr;
		return O.IsValid() && O->TryGetObjectField(Key, Out) && Out ? *Out : nullptr;
	}

	const TArray<TSharedPtr<FJsonValue>>& Arr(const TSharedPtr<FJsonObject>& O, const TCHAR* Key)
	{
		static const TArray<TSharedPtr<FJsonValue>> Empty;
		const TArray<TSharedPtr<FJsonValue>>* Out = nullptr;
		return O.IsValid() && O->TryGetArrayField(Key, Out) && Out ? *Out : Empty;
	}

	bool Vec(const TSharedPtr<FJsonObject>& O, const TCHAR* Key, FVector& Out)
	{
		const TArray<TSharedPtr<FJsonValue>>& A = Arr(O, Key);
		if (A.Num() < 3) return false;
		Out = FVector(A[0]->AsNumber(), A[1]->AsNumber(), A[2]->AsNumber());
		return true;
	}

	/** "11 Nov 2026" from an ISO date or date-time (ACC due dates are plain dates). */
	FString Day(const FString& Iso)
	{
		if (Iso.IsEmpty()) return FString();
		FDateTime T;
		if (!FDateTime::ParseIso8601(*Iso, T)) return Iso.Left(10);
		static const TCHAR* M[] = { TEXT("Jan"), TEXT("Feb"), TEXT("Mar"), TEXT("Apr"), TEXT("May"), TEXT("Jun"), TEXT("Jul"), TEXT("Aug"), TEXT("Sep"), TEXT("Oct"), TEXT("Nov"), TEXT("Dec") };
		return FString::Printf(TEXT("%d %s %d"), T.GetDay(), M[T.GetMonth() - 1], T.GetYear());
	}

	FString LocalClock(const FDateTime& Utc)
	{
		const FDateTime Local = Utc + (FDateTime::Now() - FDateTime::UtcNow());
		return FString::Printf(TEXT("%02d:%02d"), Local.GetHour(), Local.GetMinute());
	}

	FString Who(const TSharedPtr<FJsonObject>& Person)
	{
		const FString Name = Str(Person, TEXT("name"));
		return !Name.IsEmpty() ? Name : Person.IsValid() ? FString(TEXT("Unknown member")) : FString();
	}

	FString LevelName(const FString& PackagePath) { return FPaths::GetBaseFilename(PackagePath); }

	/** The feed's snapshot (schema lecg-acc-issues@1) -> this level's issues. False when it is not a snapshot. */
	bool Parse(const FString& Json, FFeed& F, FString& OutError)
	{
		TSharedPtr<FJsonObject> Root;
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Root) || !Root.IsValid())
		{
			OutError = TEXT("not JSON");
			return false;
		}
		if (Str(Root, TEXT("schema")) != TEXT("lecg-acc-issues@1"))
		{
			OutError = TEXT("schema lecg-acc-issues@1 expected");
			return false;
		}
		F.ProjectId = Str(Root, TEXT("projectId"));
		const TSharedPtr<FJsonObject> Health = Obj(Root, TEXT("health"));
		F.Health = Str(Health, TEXT("state"));
		FDateTime Last;
		F.bHaveSuccess = FDateTime::ParseIso8601(*Str(Health, TEXT("lastSuccessAt")), Last);
		if (F.bHaveSuccess) F.LastSuccessUtc = Last;
		// this level's model files: their pins without a viewer placement still list here (a 2D sheet pin, a discipline file
		// the level does not hold), never on another level
		TSet<FString> LevelUrns;
		for (const TSharedPtr<FJsonValue>& M : Arr(Root, TEXT("models")))
		{
			const TSharedPtr<FJsonObject> MO = M->AsObject();
			if (LevelName(Str(MO, TEXT("level"))) != F.Level) continue;
			for (const TSharedPtr<FJsonValue>& U : Arr(MO, TEXT("urns"))) LevelUrns.Add(U->AsString());
		}
		F.All.Reset();
		for (const TSharedPtr<FJsonValue>& V : Arr(Root, TEXT("issues")))
		{
			const TSharedPtr<FJsonObject> I = V->AsObject();
			if (!I.IsValid()) continue;
			TSharedPtr<FJsonObject> Placed;
			FString PlacedGuid;
			bool bOnLevel = false;
			int32 PinVersion = 0;
			for (const TSharedPtr<FJsonValue>& PV : Arr(I, TEXT("pins")))
			{
				const TSharedPtr<FJsonObject> Pin = PV->AsObject();
				const TSharedPtr<FJsonObject> Viewer = Obj(Pin, TEXT("viewer"));
				if (Viewer.IsValid() && LevelName(Str(Viewer, TEXT("level"))) == F.Level)
				{
					Placed = Viewer;
					PlacedGuid = Str(Pin, TEXT("ifcGuid"));
					bOnLevel = true;
					double Ver = 0.0;
					PinVersion = Pin->TryGetNumberField(TEXT("createdAtVersion"), Ver) ? int32(Ver) : 0;
					break;
				}
				FString Urn = Str(Pin, TEXT("urn"));
				int32 At = INDEX_NONE;
				if (Urn.FindChar(TEXT('@'), At)) Urn.LeftInline(At);
				if (LevelUrns.Contains(Urn)) bOnLevel = true;
			}
			if (!bOnLevel) continue;
			FIssue& Out = F.All.AddDefaulted_GetRef();
			FRow& R = Out.Row;
			R.Id = Str(I, TEXT("id"));
			double Number = 0.0;
			Out.DisplayId = I->TryGetNumberField(TEXT("displayId"), Number) ? int32(Number) : 0;
			R.Number = Out.DisplayId > 0 ? FString::Printf(TEXT("#%d"), Out.DisplayId) : FString(TEXT("#"));
			R.Title = Str(I, TEXT("title"));
			R.Status = Str(I, TEXT("status"));
			R.StatusLabel = StatusLabel(R.Status);
			Out.Group = StatusGroup(R.Status);
			const FString Sub = Str(Obj(I, TEXT("subtype")), TEXT("name")), Type = Str(Obj(I, TEXT("type")), TEXT("name"));
			R.TypeName = Type;
			R.SubtypeName = Sub;
			R.Type = !Type.IsEmpty() && !Sub.IsEmpty() && Sub != Type ? Type + TEXT(" > ") + Sub : !Sub.IsEmpty() ? Sub : Type;     // ACC's "Coordination > Clash"
			R.StartDate = Day(Str(I, TEXT("startDate")));
			R.Location = Str(I, TEXT("locationDetails"));
			R.RootCause = Str(Obj(I, TEXT("rootCause")), TEXT("name"));
			for (const TSharedPtr<FJsonValue>& WV : Arr(I, TEXT("watchers"))) { const FString Wn = Who(WV->AsObject()); if (!Wn.IsEmpty()) R.Watchers.Add(Wn); }
			const FString ClosedAt = Day(Str(I, TEXT("closedAt")));
			if (!ClosedAt.IsEmpty()) { const FString ClosedBy = Who(Obj(I, TEXT("closedBy"))); R.Closed = ClosedAt + (ClosedBy.IsEmpty() ? FString() : TEXT("  ·  ") + ClosedBy); }
			const TSharedPtr<FJsonObject> Assignee = Obj(I, TEXT("assignedTo"));
			R.Assignee = Assignee.IsValid() ? Who(Assignee) : FString(TEXT("Unassigned"));
			R.Due = Day(Str(I, TEXT("dueDate")));
			const FString By = Who(Obj(I, TEXT("createdBy")));
			R.CreatedBy = By;
			R.Created = Day(Str(I, TEXT("createdAt"))) + (By.IsEmpty() ? FString() : TEXT("  ·  ") + By);
			R.Updated = Day(Str(I, TEXT("updatedAt")));
			R.Description = Str(I, TEXT("description"));
			R.SnapshotFile = Str(I, TEXT("snapshot"));
			for (const TSharedPtr<FJsonValue>& CV : Arr(I, TEXT("comments")))
			{
				const TSharedPtr<FJsonObject> C = CV->AsObject();
				const FString Body = Str(C, TEXT("body")).TrimStartAndEnd();
				if (Body.IsEmpty()) continue;
				R.Comments.Add(FString::Printf(TEXT("%s  ·  %s:  %s"), *Who(Obj(C, TEXT("createdBy"))), *Day(Str(C, TEXT("createdAt"))), *Body));
			}
			for (const TSharedPtr<FJsonValue>& AV : Arr(I, TEXT("attachments")))
			{
				const FString Name = Str(AV->AsObject(), TEXT("name"));
				if (!Name.IsEmpty()) R.Attachments.Add(Name);
			}
			if (Placed.IsValid() && Vec(Placed, TEXT("position"), R.Pin))
			{
				R.bPlaced = true;
				R.IfcGuid = PlacedGuid;
				R.File = Str(Placed, TEXT("file"));
				R.FileVersion = PinVersion;
				R.bVerified = Str(Placed, TEXT("status")) == TEXT("verified");
				double Acc = 0.0;
				R.AccuracyCm = Placed->TryGetNumberField(TEXT("accuracyCm"), Acc) ? FMath::RoundToInt(Acc) : 0;
				const TSharedPtr<FJsonObject> Cam = Obj(Placed, TEXT("camera"));
				double Fov = 0.0;
				R.bCamera = Cam.IsValid() && Vec(Cam, TEXT("eye"), R.Eye) && Vec(Cam, TEXT("target"), R.Target) && !R.Eye.Equals(R.Target, 1.0);
				R.FovDeg = Cam.IsValid() && Cam->TryGetNumberField(TEXT("fovDeg"), Fov) ? float(Fov) : 0.f;
			}
		}
		F.All.Sort([](const FIssue& A, const FIssue& B) { return A.DisplayId > B.DisplayId; });
		F.bLoaded = true;
		return true;
	}

	/** The newest issues.json under the cache root (the feed not running): its folder is the project's. */
	FString NewestCacheFile()
	{
		const FString Root = CVarIssuesCache.GetValueOnGameThread();
		TArray<FString> Dirs;
		IFileManager::Get().FindFiles(Dirs, *FPaths::Combine(Root, TEXT("*")), false, true);
		FString Best;
		FDateTime BestAt = FDateTime::MinValue();
		for (const FString& D : Dirs)
		{
			const FString File = FPaths::Combine(Root, D, TEXT("issues.json"));
			const FDateTime At = IFileManager::Get().GetTimeStamp(*File);
			if (At > BestAt) { BestAt = At; Best = File; }
		}
		return BestAt > FDateTime::MinValue() ? Best : FString();
	}
}

void UCelestialToolsSubsystem::SetIssues(bool bOn)
{
	using namespace CelestialIssues;
	APlayerController* PC = PlayerController();
	if (!PC || bOn == View.bIssues) return;
	FFeed& F = Feed(this);
	if (bOn)
	{
		// the modes that own the camera or the screen close first (the walkthrough's way)
		if (View.bExplore) SetExplore(false);
		if (View.bMeasureMode) SetMeasureMode(false);
		if (View.bSpotGuide) SetSpotGuide(false);
		if (View.bToolWheel) SetToolWheel(false);
		if (View.bZones) SetZones(false);
		if (View.bWalkthrough) SetWalkthrough(false);
		if (View.bPhotoMode || View.VehicleStage > 0 || View.bHomeOpen || !PC->PlayerCameraManager)
		{
			ShowToast(TEXT("Issues: leave this mode first"));
			PlayUI(TEXT("UI_Negative"));
			return;
		}
		UWorld* W = GetWorld();
		F.Level = W ? LevelName(UWorld::RemovePIEPrefix(W->GetOutermost()->GetName())) : FString();
		F.NextPollAt = 0.0;          // poll at once
		F.OpenedFrame = GFrameCounter;
		F.SnapshotFor.Reset();
		View.bIssues = true;
		View.IssuesPhase = 0;
		View.IssueSel = 0;
		View.IssueCommentFirst = 0;
		View.bIssueSnapshotLarge = false;
		View.IssueSnapshot.Reset();
		View.IssuesSince = FApp::GetCurrentTime();
		// the player waits where they are: the list reads over a still view, and the arrows / sticks are the mode's
		if (APawn* Pawn = PC->GetPawn()) if (UPawnMovementComponent* M = Pawn->GetMovementComponent()) M->StopMovementImmediately();
		PC->SetIgnoreMoveInput(true);
		PC->SetIgnoreLookInput(true);
		PlayUI(TEXT("UI_Open"));
		UE_LOG(LogCelestialIssues, Display, TEXT("issues on: level %s, feed %s"), *F.Level, *CVarIssuesUrl.GetValueOnGameThread());
	}
	else
	{
		if (F.bTaken)
		{
			CelestialCameraMove::ReturnHome(this, PC, F.Cam.Get(), F.Relative, F.bAbsLoc, F.bAbsRot, F.bControlRot, F.CamFov, 0.9f, -1, F.Dip > 0);
			F.bTaken = false;
			F.Dip = 0;
		}
		if (F.bHidPawn) { if (APawn* Pawn = PC->GetPawn()) Pawn->SetActorHiddenInGame(false); F.bHidPawn = false; }
		if (View.IssueNewStage > 0) EndNewIssue();     // first: ending a draft holds the view still again, the reset below frees it
		PC->ResetIgnoreMoveInput();
		PC->ResetIgnoreLookInput();
		ClearIssueXray(true);
		if (F.Request.IsValid()) { F.Request->CancelRequest(); F.Request.Reset(); }
		F.bInFlight = false;
		View.bIssues = false;
		View.IssuesPhase = 0;
		View.IssueSnapshot.Reset();
		PlayUI(TEXT("UI_Close"));
		UE_LOG(LogCelestialIssues, Display, TEXT("issues off"));
	}
}

void UCelestialToolsSubsystem::TickIssuesInput(APlayerController* PC)
{
	using namespace CelestialIssues;
	FFeed& F = Feed(this);
	if (!PC || F.OpenedFrame == GFrameCounter) return;     // the press that opened the mode does nothing else
	if (View.bSignInOpen) { TickSignInInput(PC); return; }
	if (View.IssueNewStage > 0) { TickNewIssueInput(PC); return; }      // a new ACC issue (CelestialIssueCreate.cpp) owns the pad
	auto Pressed = [&](const FKey& K) { return PadPressed.Contains(K.GetFName()); };
	auto Key = [&](const FKey& K) { return PC->WasInputKeyJustPressed(K); };
	// Autodesk sign-in (CelestialSignIn.cpp): when this build has an APS app (lecg.Autodesk.ClientId), the list needs a signed-in
	// user - Cross / Enter signs in; signed in, Triangle (O) twice within 2.5 s signs out
	if (View.bSignInConfigured && View.IssuesPhase == 0)
	{
		const bool bSignedIn = !View.SignInUser.IsEmpty() || View.SignInState == 4;
		static double SignOutAskedAt = 0.0;
		if (!bSignedIn && View.SignInState != 1 && (Pressed(EKeys::Gamepad_FaceButton_Bottom) || Key(EKeys::Enter))) { OpenSignIn(false); return; }
		if (!bSignedIn && View.SignInState != 1 && Key(EKeys::B)) { OpenSignIn(true); return; }      // keyboard: B signs in in the PC's browser
		if (bSignedIn && (Pressed(EKeys::Gamepad_FaceButton_Top) || Key(EKeys::O)))
		{
			const double Now = FApp::GetCurrentTime();
			if (Now - SignOutAskedAt < 2.5) { SignOutAskedAt = 0.0; SignOutAutodesk(); }
			else { SignOutAskedAt = Now; ShowToast(TEXT("Triangle again signs out of Autodesk")); PlayUI(TEXT("UI_Negative")); }
			return;
		}
	}
	// a new ACC issue (phase D, CelestialIssueCreate.cpp): R2 (the pad's primary action) / N in the list, signed in
	if (View.IssuesPhase == 0 && View.bSignInConfigured && AccClient() && (Pressed(EKeys::Gamepad_RightTrigger) || PC->WasInputKeyJustPressed(EKeys::N))) { BeginNewIssue(); return; }
	const bool bShift = PC->IsInputKeyDown(EKeys::LeftShift) || PC->IsInputKeyDown(EKeys::RightShift);
	TArray<FString> Args;
	// Circle / Esc: one layer back (card -> list -> closed)
	if (Pressed(EKeys::Gamepad_FaceButton_Right) || TakeEsc(PC)) { Args.Add(TEXT("back")); IssuesCommand(Args); return; }
	if (Pressed(EKeys::Gamepad_Special_Right)) { SetPauseOpen(true); return; }
	const bool bCard = View.IssuesPhase > 0;     // the detail sidebar shows from the moment the flight starts
	if (View.IssuesPhase == 2 && F.bTaken && !View.bIssueSnapshotLarge)
	{
		if (Pressed(EKeys::Gamepad_FaceButton_Top) || Key(EKeys::X)) { SetIssueXrayMode((View.IssueXrayMode + 1) % 3); return; }
		if ((Pressed(EKeys::Gamepad_RightThumbstick) || Key(EKeys::R)) && F.bOrbit)
		{
			// back to ACC's viewpoint: a short glide (Arrive starts the orbit again from there)
			UCameraComponent* C = F.Cam.Get();
			if (C)
			{
				F.P0 = C->GetComponentLocation();
				F.Q0 = C->GetComponentQuat();
				F.Fov0 = C->FieldOfView;
				F.U = 0.f;
				F.Seconds = 0.7f;
				F.Dip = 0;
				View.IssuesPhase = 1;
				PlayUI(TEXT("UI_Whoosh"), 0.5f);
			}
			return;
		}
	}
	if (Pressed(EKeys::Gamepad_DPad_Up) || Key(EKeys::Up)) Args.Add(bCard ? TEXT("scroll") : TEXT("up")), Args.Add(TEXT("-1"));
	else if (Pressed(EKeys::Gamepad_DPad_Down) || Key(EKeys::Down)) Args.Add(bCard ? TEXT("scroll") : TEXT("down")), Args.Add(TEXT("1"));
	else if (Pressed(EKeys::Gamepad_DPad_Right) || Key(EKeys::Right)) Args.Add(bCard ? TEXT("tab") : TEXT("filter")), Args.Add(TEXT("+"));
	else if (Pressed(EKeys::Gamepad_DPad_Left) || Key(EKeys::Left)) Args.Add(bCard ? TEXT("tab") : TEXT("filter")), Args.Add(TEXT("-"));
	else if (Pressed(EKeys::Gamepad_FaceButton_Bottom) || Key(EKeys::Enter)) Args.Add(TEXT("go"));
	else if (Pressed(EKeys::Gamepad_RightShoulder) || (Key(EKeys::G) && !bShift)) Args.Add(TEXT("next"));
	else if (Pressed(EKeys::Gamepad_LeftShoulder) || (Key(EKeys::G) && bShift)) Args.Add(TEXT("prev"));
	else if (Pressed(EKeys::Gamepad_FaceButton_Left) || Key(EKeys::C)) Args.Add(TEXT("snapshot"));
	if (Args.Num()) IssuesCommand(Args);
}

namespace CelestialIssues
{
	/** The bubble's black between ACC's view and the standing view (0-1, drawn by the overlay); defined with FXray below. */
	float BubbleBlack(const UObject* Owner);
	/** The issues view's exposure rule, once a frame (see its definition). */
	void TickIssueExposure(const UObject* Owner, UCameraComponent* Cam, bool bTaken, int32 Mode, APlayerCameraManager* PCM);
	/** A camera cut two frames from now (the exposure meets the new view; see FXray::CutFrame). */
	void CutSoon(const UObject* Owner);
}

void UCelestialToolsSubsystem::TickIssues(APlayerController* PC, float DeltaTime)
{
	using namespace CelestialIssues;
	FFeed& F = Feed(this);
	UWorld* W = GetWorld();
	APlayerCameraManager* PCM = PC ? PC->PlayerCameraManager.Get() : nullptr;
	// another mode took over (the menu's photo mode, zoning or projects, a level change): close at once
	if (!W || !PCM || View.bPhotoMode || View.VehicleStage > 0 || View.bHomeOpen || View.bExplore || View.bZones || View.bWalkthrough || View.bSpotGuide)
	{
		SetIssues(false);
		return;
	}
	const double Now = FApp::GetCurrentTime();
	const FString Prev = View.IssueRows.IsValidIndex(View.IssueSel) ? View.IssueRows[View.IssueSel].Id : FString();
	bool bRows = false;

	// --- the feed: a test file, else the local feed (ETag), else its last cache
	auto AfterLoad = [&](const FString& Json, const FString& Source, const FString& MediaDir)
	{
		FString Err;
		if (Parse(Json, F, Err))
		{
			F.Source = Source;
			F.MediaDir = MediaDir.IsEmpty() ? FPaths::Combine(CVarIssuesCache.GetValueOnGameThread(), F.ProjectId, TEXT("media")) : MediaDir;
			F.LastAnswerAt = Now;
			bRows = true;
			UE_LOG(LogCelestialIssues, Display, TEXT("issues snapshot (%s): %d on level %s, feed %s"), *Source, F.All.Num(), *F.Level, *F.Health);
		}
		else
		{
			UE_LOG(LogCelestialIssues, Warning, TEXT("issues snapshot (%s) unreadable: %s"), *Source, *Err);
		}
	};
	// this build's own ACC client (an APS app is configured, CelestialAccClient.cpp): the signed-in user's issues, no feed and no
	// dashboard; the local feed stays for builds without an APS app, a test file for scripted runs
	const bool bOwnClient = View.bSignInConfigured && CVarIssuesFile.GetValueOnGameThread().IsEmpty();
	FCelestialAccClient* const OwnClient = bOwnClient ? AccClient() : nullptr;
	if (bOwnClient)
	{
		if (OwnClient && OwnClient->GetSnapshotSerial() != F.ClientSerial)
		{
			F.ClientSerial = OwnClient->GetSnapshotSerial();
			if (OwnClient->GetSnapshotJson().IsEmpty()) { F.All.Reset(); F.bLoaded = false; bRows = true; }
			else AfterLoad(OwnClient->GetSnapshotJson(), TEXT("acc"), OwnClient->GetMediaDir());
		}
		else if (!OwnClient && F.Source == TEXT("acc"))
		{
			// signed out: nothing of that user's ACC stays on screen
			F.All.Reset();
			F.bLoaded = false;
			F.ClientSerial = 0;
			F.Source.Reset();
			bRows = true;
		}
	}
	else if (!F.bInFlight && Now >= F.NextPollAt)
	{
		F.NextPollAt = Now + FMath::Max(1.f, CVarIssuesPoll.GetValueOnGameThread());
		const FString TestFile = CVarIssuesFile.GetValueOnGameThread();
		if (!TestFile.IsEmpty())
		{
			FString Json;
			if (FFileHelper::LoadFileToString(Json, *TestFile)) AfterLoad(Json, TEXT("file"), FPaths::Combine(FPaths::GetPath(TestFile), TEXT("media")));
		}
		else
		{
			F.bInFlight = true;
			F.Request = FHttpModule::Get().CreateRequest();
			F.Request->SetURL(CVarIssuesUrl.GetValueOnGameThread());
			F.Request->SetVerb(TEXT("GET"));
			F.Request->SetTimeout(4.f);
			if (!F.ETag.IsEmpty() && F.bLoaded) F.Request->SetHeader(TEXT("If-None-Match"), F.ETag);
			TWeakObjectPtr<UCelestialToolsSubsystem> WeakThis(this);
			F.Request->OnProcessRequestComplete().BindLambda([WeakThis](FHttpRequestPtr Req, FHttpResponsePtr Resp, bool bOk)
			{
				UCelestialToolsSubsystem* Self = WeakThis.Get();
				if (!Self) return;
				FFeed& Fd = Feed(Self);
				Fd.bInFlight = false;     // the request itself is released when the next poll replaces it (not inside its own callback)
				const int32 Code = bOk && Resp.IsValid() ? Resp->GetResponseCode() : 0;
				if (Code == 304)
				{
					// unchanged list: the feed's health still comes on the headers (a stale body said "LIVE · 2 MIN", test 2026-11-11)
					Fd.LastAnswerAt = FApp::GetCurrentTime();
					Fd.Source = TEXT("feed");
					const FString State = Resp->GetHeader(TEXT("X-Feed-State"));
					if (!State.IsEmpty()) Fd.Health = State;
					FDateTime Last;
					if (FDateTime::ParseIso8601(*Resp->GetHeader(TEXT("X-Feed-Last-Success")), Last)) { Fd.LastSuccessUtc = Last; Fd.bHaveSuccess = true; }
					return;
				}
				if (Code == 200)
				{
					FString Err;
					if (Parse(Resp->GetContentAsString(), Fd, Err))
					{
						Fd.ETag = Resp->GetHeader(TEXT("ETag"));
						Fd.Source = TEXT("feed");
						Fd.MediaDir = FPaths::Combine(CVarIssuesCache.GetValueOnGameThread(), Fd.ProjectId, TEXT("media"));
						Fd.LastAnswerAt = FApp::GetCurrentTime();
						Self->View.IssuesTotal = -1;      // TickIssues rebuilds the rows
						UE_LOG(LogCelestialIssues, Display, TEXT("issues feed: %d on level %s, feed %s"), Fd.All.Num(), *Fd.Level, *Fd.Health);
					}
					else UE_LOG(LogCelestialIssues, Warning, TEXT("issues feed answer unreadable: %s"), *Err);
					return;
				}
				// no feed: its last cache, said as such
				if (Fd.Source != TEXT("cache") || !Fd.bLoaded)
				{
					const FString File = NewestCacheFile();
					FString Json, Err;
					if (!File.IsEmpty() && FFileHelper::LoadFileToString(Json, *File) && Parse(Json, Fd, Err))
					{
						Fd.MediaDir = FPaths::Combine(FPaths::GetPath(File), TEXT("media"));
						Self->View.IssuesTotal = -1;
						UE_LOG(LogCelestialIssues, Display, TEXT("issues: feed not answering (HTTP %d), cache %s: %d on level"), Code, *File, Fd.All.Num());
					}
					else if (!Fd.bLoaded) UE_LOG(LogCelestialIssues, Display, TEXT("issues: feed not answering (HTTP %d) and no cache"), Code);
				}
				Fd.Source = TEXT("cache");
			});
			F.Request->ProcessRequest();
		}
	}
	if (View.IssuesTotal < 0) bRows = true;

	// --- the rows: this filter, the selection kept on the same issue
	if (bRows)
	{
		View.IssueRows.Reset();
		View.IssuesUnplaced = 0;
		for (const FIssue& I : F.All)
		{
			if (!InFilter(View.IssueFilter, I.Group)) continue;
			View.IssueRows.Add(I.Row);
			if (!I.Row.bPlaced) ++View.IssuesUnplaced;
		}
		View.IssuesTotal = F.All.Num();
		const int32 Kept = View.IssueRows.IndexOfByPredicate([&](const FRow& R) { return R.Id == Prev; });
		View.IssueSel = Kept != INDEX_NONE ? Kept : FMath::Clamp(View.IssueSel, 0, FMath::Max(0, View.IssueRows.Num() - 1));
	}
	if (bOwnClient)
	{
		// the client's own health, every frame (the snapshot serial moves only when the data does)
		const CelestialAcc::FHealth H = OwnClient ? OwnClient->GetHealth(FPlatformTime::Seconds()) : CelestialAcc::FHealth();
		FDateTime Last;
		const bool bLast = FDateTime::ParseIso8601(*H.LastSuccessAt, Last);
		const FString AsOf = bLast ? LocalClock(Last) : F.bLoaded && F.bHaveSuccess ? LocalClock(F.LastSuccessUtc) : FString();
		View.bIssuesFeedWarn = true;
		if (!OwnClient) View.IssuesFeedLabel = TEXT("SIGNED OUT");
		else if (H.State == TEXT("live") && bLast)
		{
			const double Age = FMath::Max(0.0, (FDateTime::UtcNow() - Last).GetTotalSeconds());
			View.IssuesFeedLabel = FString::Printf(TEXT("LIVE  ·  %s"), Age < 60.0 ? *FString::Printf(TEXT("%d S"), int32(Age)) : *FString::Printf(TEXT("%d MIN"), int32(Age / 60.0)));
			View.bIssuesFeedWarn = false;
		}
		else if (H.State == TEXT("rate_limited")) View.IssuesFeedLabel = TEXT("AUTODESK ASKED TO WAIT  ·  RETRYING");
		else if (H.State == TEXT("reconnect_required")) View.IssuesFeedLabel = TEXT("SIGN IN AGAIN");
		else if (H.State == TEXT("starting")) View.IssuesFeedLabel = AsOf.IsEmpty() ? FString(TEXT("CONNECTING")) : TEXT("CONNECTING  ·  AS OF ") + AsOf;
		else View.IssuesFeedLabel = AsOf.IsEmpty() ? FString(TEXT("ACC NOT ANSWERING  ·  RETRYING")) : TEXT("OFFLINE  ·  AS OF ") + AsOf;
	}
	// the freshness chip says what the list is: live, the feed's last good time, or why it is not live
	else if (!F.bLoaded) { View.IssuesFeedLabel = F.bInFlight || Now - View.IssuesSince < 4.0 ? TEXT("CONNECTING") : TEXT("FEED OFFLINE"); View.bIssuesFeedWarn = !F.bInFlight; }
	else if (F.Source == TEXT("file")) { View.IssuesFeedLabel = TEXT("TEST FILE"); View.bIssuesFeedWarn = true; }
	else if (F.Source == TEXT("cache")) { View.IssuesFeedLabel = F.bHaveSuccess ? TEXT("FEED OFFLINE  ·  AS OF ") + LocalClock(F.LastSuccessUtc) : FString(TEXT("FEED OFFLINE")); View.bIssuesFeedWarn = true; }
	else if (F.Health == TEXT("reconnect_required")) { View.IssuesFeedLabel = TEXT("RECONNECT AUTODESK IN THE DASHBOARD"); View.bIssuesFeedWarn = true; }
	else if (F.Health == TEXT("rate_limited")) { View.IssuesFeedLabel = TEXT("AUTODESK ASKED TO WAIT  ·  RETRYING"); View.bIssuesFeedWarn = true; }
	else if (F.Health == TEXT("live") && F.bHaveSuccess)
	{
		const double Age = FMath::Max(0.0, (FDateTime::UtcNow() - F.LastSuccessUtc).GetTotalSeconds());
		View.IssuesFeedLabel = FString::Printf(TEXT("LIVE  ·  %s"), Age < 60.0 ? *FString::Printf(TEXT("%d S"), int32(Age)) : *FString::Printf(TEXT("%d MIN"), int32(Age / 60.0)));
		View.bIssuesFeedWarn = false;
	}
	else { View.IssuesFeedLabel = F.bHaveSuccess ? TEXT("STALE  ·  AS OF ") + LocalClock(F.LastSuccessUtc) : FString(TEXT("CONNECTING")); View.bIssuesFeedWarn = true; }
	View.IssuesNote = !F.bLoaded ? FString(bOwnClient ? TEXT("Reading this project's issues from ACC...") : TEXT("Start the issues feed (Start-IssuesFeed.cmd) to see ACC issues"))
		: View.IssuesTotal == 0 ? FString(TEXT("No issues on this model in ACC yet"))
		: View.IssueRows.Num() == 0 ? FString::Printf(TEXT("No %s issues"), *FString(FilterName(View.IssueFilter)).ToLower()) : FString();

	// --- the selected issue's ACC snapshot (the feed caches it beside issues.json)
	const FRow* Sel = View.IssueRows.IsValidIndex(View.IssueSel) ? &View.IssueRows[View.IssueSel] : nullptr;
	const FString Want = Sel && !Sel->SnapshotFile.IsEmpty() ? FPaths::Combine(F.MediaDir, Sel->SnapshotFile) : FString();
	if (Want != F.SnapshotFor)
	{
		F.SnapshotFor = Want;
		View.IssueSnapshot = !Want.IsEmpty() && FPaths::FileExists(Want) ? LoadImageFile(Want) : nullptr;
		if (!View.IssueSnapshot.IsValid()) F.SnapshotFor.Reset();     // try again next tick (the feed may still be downloading it)
	}

	// --- pins behind walls draw dimmer (a trace from the eye, 4 times a second)
	if (Now >= F.NextVisAt)
	{
		F.NextVisAt = Now + 0.25;
		const FVector Eye = PCM->GetCameraLocation();
		FCollisionQueryParams Q(SCENE_QUERY_STAT(CelestialIssuePins), false, PC->GetPawn());
		for (FRow& R : View.IssueRows)
		{
			if (!R.bPlaced) continue;
			FHitResult Hit;
			R.bVisible = !W->LineTraceSingleByChannel(Hit, Eye, R.Pin, ECC_Visibility, Q) || FVector::Dist(Hit.ImpactPoint, R.Pin) < 60.0;
		}
	}

	// the black of a jump (the dip through the building, the bubble's move), drawn by the overlay so the meter never sees it
	{
		float Black = 0.f;
		if (F.Dip == 1) Black = FMath::Clamp(F.DipT / DipOut, 0.f, 1.f);
		else if (F.Dip == 2) Black = 1.f;
		else if (F.Dip == 3) Black = FMath::Clamp(1.f - F.DipT / DipIn, 0.f, 1.f);
		View.IssueBlack = F.bTaken ? FMath::Max(Black, CelestialIssues::BubbleBlack(this)) : 0.f;
	}
	CelestialIssues::TickIssueExposure(this, F.Cam.Get(), F.bTaken, View.IssueXrayMode, PCM);
	TickIssueXray();
	if (View.IssueNewStage > 0) TickNewIssue(PC, DeltaTime);
	if (View.IssuesPhase == 2 && F.bTaken && !View.bIssueSnapshotLarge) TickIssueOrbit(PC, DeltaTime);

	// --- the camera's flight to the issue (phase 1), then its card (phase 2)
	UCameraComponent* Cam = F.Cam.Get();
	if (View.IssuesPhase == 1 && F.bTaken && Cam)
	{
		auto Arrive = [&]()
		{
			Cam->SetWorldLocationAndRotation(F.P1, F.Q1);
			Cam->SetFieldOfView(F.Fov1);
			View.IssuesPhase = 2;
			View.IssueCommentFirst = 0;
			F.bOrbit = false;
			View.bIssueOrbited = false;
			F.OrbPivot = Sel && Sel->bPlaced ? Sel->Pin : F.P1 + F.Q1.GetForwardVector() * 600.0;
			{
				const FVector D = F.OrbPivot - F.P1;
				F.OrbDist = FMath::Clamp(float(D.Size()), 120.f, 12000.f);
				const FRotator R0 = D.Rotation();
				F.OrbYaw = float(R0.Yaw);
				F.OrbPitch = float(R0.Pitch);
			}
			RetargetIssueXray();
			PlayUI(TEXT("UI_Confirm"));
			FCelestialDualSense::Get().Pulse(0.4f, 0.05f);
			UE_LOG(LogCelestialIssues, Display, TEXT("issues: at %s %s"), Sel ? *Sel->Number : TEXT("?"), *F.P1.ToCompactString());
		};
		if (F.Dip > 0)
		{
			F.DipT += DeltaTime;
			if (F.Dip == 1 && F.DipT >= DipOut)
			{
				F.Dip = 2;
				F.DipT = 0.f;
				Cam->SetWorldLocationAndRotation(F.P1, F.Q1);
				Cam->SetFieldOfView(F.Fov1);
				CelestialIssues::CutSoon(this);            // the exposure meets the new place at once, in the black (and TSR starts over)
			}
			else if (F.Dip == 2 && F.DipT >= DipBlack) { F.Dip = 3; F.DipT = 0.f; }
			else if (F.Dip == 3 && F.DipT >= DipIn) { F.Dip = 0; Arrive(); }
		}
		else
		{
			F.U = FMath::Min(1.f, F.U + DeltaTime / FMath::Max(0.1f, F.Seconds));
			const float E = F.U * F.U * (3.f - 2.f * F.U);
			Cam->SetWorldLocationAndRotation(FMath::Lerp(F.P0, F.P1, double(E)), FQuat::Slerp(F.Q0, F.Q1, E));
			Cam->SetFieldOfView(FMath::Lerp(F.Fov0, F.Fov1, E));
			if (F.U >= 1.f) Arrive();
		}
	}
}

namespace CelestialIssues { void ProbeXray(UCelestialToolsSubsystem* Tools, APlayerController* PC, float SX, float SY); }

void UCelestialToolsSubsystem::IssuesCommand(const TArray<FString>& Args)
{
	using namespace CelestialIssues;
	FFeed& F = Feed(this);
	const FString Verb = Args.Num() ? Args[0].ToLower() : FString(TEXT("log"));
	APlayerController* PC = PlayerController();
	APlayerCameraManager* PCM = PC ? PC->PlayerCameraManager.Get() : nullptr;
	const int32 N = View.IssueRows.Num();
	auto Step = [&](int32 Dir, bool bPlacedOnly) -> bool
	{
		for (int32 k = 1; k <= N; ++k)
		{
			const int32 i = ((View.IssueSel + Dir * k) % N + N) % N;
			if (bPlacedOnly && !View.IssueRows[i].bPlaced) continue;
			if (i == View.IssueSel) return false;
			View.IssueSel = i;
			View.IssueCommentFirst = 0;
			return true;
		}
		return false;
	};
	// the flight from wherever the camera is now (the player's view, or the last issue) to this issue's ACC viewpoint
	auto Go = [&]() -> bool
	{
		if (!View.IssueRows.IsValidIndex(View.IssueSel) || !PC || !PCM) return false;
		const FRow& R = View.IssueRows[View.IssueSel];
		if (FCelestialAccClient* Acc = AccClient()) Acc->Prioritize(R.Id);     // its comments, attachments and snapshot first
		if (!R.bPlaced)
		{
			// no 3D pin on this level (a 2D sheet pin, another file): its details open where the camera is
			View.IssuesPhase = 2;
			View.IssueTab = 0;
			View.IssueScroll = 0.f;
			ShowToast(TEXT("No 3D pin on this model  ·  details only"));
			PlayUI(TEXT("UI_Open"));
			return true;
		}
		if (!F.bTaken)
		{
			CelestialCameraMove::Settle(true);
			APawn* Pawn = PC->GetPawn();
			UCameraComponent* Best = nullptr;
			if (Pawn)
			{
				const FVector Pov = PCM->GetCameraCacheView().Location;
				TArray<UCameraComponent*> Cameras;
				Pawn->GetComponents(Cameras);
				double BestD = TNumericLimits<double>::Max();
				for (UCameraComponent* C : Cameras)
				{
					const double D = FVector::DistSquared(C->GetComponentLocation(), Pov) + (C->IsActive() ? 0.0 : 1e12);
					if (D < BestD) { BestD = D; Best = C; }
				}
			}
			if (!Best || !Pawn || PC->GetViewTarget() != Pawn)
			{
				ShowToast(TEXT("Issues: the view is busy  ·  try again in a moment"));
				PlayUI(TEXT("UI_Negative"));
				return false;
			}
			F.Cam = Best;
			F.Relative = Best->GetRelativeTransform();
			F.bAbsLoc = Best->IsUsingAbsoluteLocation();
			F.bAbsRot = Best->IsUsingAbsoluteRotation();
			F.bControlRot = Best->bUsePawnControlRotation;
			F.CamFov = Best->FieldOfView;
			const FVector PovLoc = PCM->GetCameraLocation();
			const FRotator PovRot = PCM->GetCameraRotation();
			Best->bUsePawnControlRotation = false;
			Best->SetUsingAbsoluteLocation(true);
			Best->SetUsingAbsoluteRotation(true);
			Best->SetWorldLocationAndRotation(PovLoc, PovRot);
			F.bTaken = true;
			if (!Pawn->IsHidden()) { Pawn->SetActorHiddenInGame(true); F.bHidPawn = true; }
		}
		UCameraComponent* Cam = F.Cam.Get();
		if (!Cam) return false;
		// where to stand: the ACC camera the pin was made from. Without one (an issue made outside the 3D viewer): the clearest of
		// 12 directions round the pin, 1.2 m above it, up to 7 m out and 60 cm short of whatever stands there, that still sees the
		// pin - a fixed "7 m back" put the camera inside a duct (test 2026-11-11, issue #904)
		FVector Eye = R.Eye, Look = R.Target;
		if (R.bCamera)
		{
			// the feed frames the pin along ACC's view direction. Measured from the pin: something within 3 m of it (the pin is
			// buried, in a wall, under a slab - ACC issue #5 is a conduit 1.3 m under grade) keeps ACC's eye and the pin draws dimmed
			// through it (pulling in put the camera underground, test 2026-11-11); a wall farther out moves the eye in along the
			// same line, 60 cm short of it
			FCollisionQueryParams QE(SCENE_QUERY_STAT(CelestialIssueEye), false, PC->GetPawn());
			FHitResult H;
			if (GetWorld()->LineTraceSingleByChannel(H, R.Pin, Eye, ECC_Visibility, QE) && H.Distance > 300.0)
			{
				const FVector Dir = (Eye - R.Pin).GetSafeNormal();
				Eye = R.Pin + Dir * (double(H.Distance) - 60.0);
			}
		}
		else
		{
			FCollisionQueryParams QE(SCENE_QUERY_STAT(CelestialIssueEye), false, PC->GetPawn());
			const FVector Base = R.Pin + FVector(0.0, 0.0, 120.0);
			const FVector Toward = (Cam->GetComponentLocation() - R.Pin).GetSafeNormal2D();
			double BestScore = -1.0;
			for (int32 k = 0; k < 12; ++k)
			{
				const FVector Dir = FRotator(0.f, 30.f * k, 0.f).Vector();
				FHitResult H;
				const bool bHit = GetWorld()->SweepSingleByChannel(H, Base, Base + Dir * 700.0, FQuat::Identity, ECC_Visibility, FCollisionShape::MakeSphere(25.f), QE);
				const double Clear = bHit ? FMath::Max(0.0, double(H.Distance) - 60.0) : 700.0;
				if (Clear < 150.0) continue;
				const FVector Cand = Base + Dir * Clear;
				FHitResult Sight;
				if (GetWorld()->LineTraceSingleByChannel(Sight, Cand, R.Pin, ECC_Visibility, QE) && FVector::Dist(Sight.ImpactPoint, R.Pin) > 60.0) continue;
				// longer clearance first, then the side the player looks from
				const double Score = Clear + 80.0 * FVector::DotProduct(Dir, Toward.IsNearlyZero() ? Dir : Toward);
				if (Score > BestScore) { BestScore = Score; Eye = Cand; }
			}
			if (BestScore < 0.0) Eye = Base + (Toward.IsNearlyZero() ? FVector::ForwardVector : Toward) * 250.0;     // nothing clear: close in, on the player's side
			Look = R.Pin;
		}
		F.P0 = Cam->GetComponentLocation();
		F.Q0 = Cam->GetComponentQuat();
		F.P1 = Eye;
		F.Q1 = FRotationMatrix::MakeFromX(Look - Eye).ToQuat();
		F.Fov0 = Cam->FieldOfView;
		// ACC's field of view is vertical; the camera's is horizontal at this viewport's aspect
		float Aspect = 16.f / 9.f;
		if (GEngine && GEngine->GameViewport)
		{
			FVector2D VS;
			GEngine->GameViewport->GetViewportSize(VS);
			if (VS.Y > 1.0) Aspect = float(VS.X / VS.Y);
		}
		F.Fov1 = R.FovDeg > 1.f ? FMath::Clamp(FMath::RadiansToDegrees(2.f * FMath::Atan(FMath::Tan(FMath::DegreesToRadians(R.FovDeg) * 0.5f) * Aspect)), 30.f, 110.f) : F.CamFov;
		const double DistM = FVector::Dist(F.P0, F.P1) / 100.0;
		F.Seconds = FMath::Clamp(float(DistM / 14.0), 1.1f, 3.0f);
		F.U = 0.f;
		// a path through the building dips through black instead
		FHitResult Hit;
		FCollisionQueryParams Q(SCENE_QUERY_STAT(CelestialIssueFlight), false, PC->GetPawn());
		const bool bBlocked = DistM > 0.5 && GetWorld()->SweepSingleByChannel(Hit, F.P0, F.P1, FQuat::Identity, ECC_Visibility, FCollisionShape::MakeSphere(30.f), Q);
		F.Dip = bBlocked ? 1 : 0;
		F.DipT = 0.f;
		// (the dip's black is the overlay's: View.IssueBlack, from F.Dip)
		View.IssuesPhase = 1;
		View.bIssueSnapshotLarge = false;
		View.IssueTab = 0;
		View.IssueScroll = 0.f;
		PlayUI(TEXT("UI_Whoosh"));
		UE_LOG(LogCelestialIssues, Display, TEXT("issues: go %s (%s) %.0f m, %s, ACC camera %d, fov %.1f"), *R.Number, *R.Title, DistM, bBlocked ? TEXT("dip") : TEXT("glide"),
			int32(R.bCamera), F.Fov1);
		return true;
	};

	if (Verb == TEXT("on")) SetIssues(true);
	else if (Verb == TEXT("off")) SetIssues(false);
	// the ACC client's test verbs work with the mode closed
	else if (Verb == TEXT("new")) { NewIssueCommand(Args); return; }
	else if (Verb == TEXT("sync"))
	{
		if (FCelestialAccClient* Acc = AccClient()) Acc->SyncNow();
	}
	else if (Verb == TEXT("dump") && Args.Num() > 1)
	{
		// the ACC client's snapshot as the view reads it (phase B compares it with the dashboard feed's); names, never a secret
		FCelestialAccClient* Acc = AccClient();
		const FString Json = Acc ? Acc->GetSnapshotJson() : FString();
		const bool bSaved = !Json.IsEmpty() && FFileHelper::SaveStringToFile(Json, *Args[1], FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		UE_LOG(LogCelestialIssues, Display, TEXT("lecg.Issues dump: %s (%d chars, client %d, state %s, %d issues in the client)"), bSaved ? TEXT("written") : TEXT("nothing written"),
			Json.Len(), Acc ? 1 : 0, Acc ? *Acc->GetHealth(FPlatformTime::Seconds()).State : TEXT("-"), Acc ? Acc->GetState().Issues.Num() : 0);
	}
	else if (Verb == TEXT("replay") && Args.Num() > 2)
	{
		// offline, no network: the dashboard feed's raw state.json through this port's snapshot - the equivalence test of phase B
		FString StateJson, CfgJson, Err;
		CelestialAcc::FState S;
		CelestialAcc::FConfig Cfg;
		const FString CfgFile = FPaths::Combine(CelestialAcc::DataDir(BuildRootDir()), TEXT("acc-issues.json"));
		if (FFileHelper::LoadFileToString(StateJson, *Args[1]) && S.LoadFeedState(StateJson, Err) && FFileHelper::LoadFileToString(CfgJson, *CfgFile) && Cfg.Parse(CfgJson, Err))
		{
			CelestialAcc::FHealth Health;
			Health.State = TEXT("live");
			const FString Out = CelestialAcc::CompactJson(CelestialAcc::BuildSnapshot(S, Health, CelestialAcc::IsoUtc(FDateTime::UtcNow()), &Cfg).ToSharedPtr());
			const bool bSaved = FFileHelper::SaveStringToFile(Out, *Args[2], FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
			UE_LOG(LogCelestialIssues, Display, TEXT("lecg.Issues replay: %d issues, %d deleted -> %s (%s)"), S.Issues.Num(), S.Deleted.Num(), *Args[2],
				bSaved ? TEXT("written") : TEXT("write failed"));
		}
		else UE_LOG(LogCelestialIssues, Warning, TEXT("lecg.Issues replay: %s"), Err.IsEmpty() ? TEXT("file not readable") : *Err);
	}
	else if (!View.bIssues) {}
	else if (Verb == TEXT("back"))
	{
		// one layer at a time: the snapshot over the card first (test 2026-11-11: Circle on the full-screen snapshot went back to the list)
		if (View.bIssueSnapshotLarge) { View.bIssueSnapshotLarge = false; PlayUI(TEXT("UI_Close")); }
		else if (View.IssuesPhase > 0 && F.bTaken)
		{
			// back to the list: the camera goes home (a glide, or a dip when the building is in between - ReturnHome decides)
			ClearIssueXray(false);
			if (PC) CelestialCameraMove::ReturnHome(this, PC, F.Cam.Get(), F.Relative, F.bAbsLoc, F.bAbsRot, F.bControlRot, F.CamFov, 0.9f, -1, F.Dip > 0);
			F.bTaken = false;
			F.Dip = 0;
			if (F.bHidPawn && PC) { if (APawn* Pawn = PC->GetPawn()) Pawn->SetActorHiddenInGame(false); F.bHidPawn = false; }
			View.IssuesPhase = 0;
			View.bIssueSnapshotLarge = false;
			PlayUI(TEXT("UI_Close"));
		}
		else if (View.IssuesPhase > 0) { View.IssuesPhase = 0; PlayUI(TEXT("UI_Close")); }     // an unplaced issue's details
		else SetIssues(false);
	}
	else if (Verb == TEXT("probe") && Args.Num() >= 3 && PC) CelestialIssues::ProbeXray(this, PC, FCString::Atof(*Args[1]), FCString::Atof(*Args[2]));
	else if (Verb == TEXT("up") || Verb == TEXT("down"))
	{
		if (N > 0 && Step(Verb == TEXT("up") ? -1 : 1, false)) PlayUI(TEXT("UI_Tick"));
	}
	else if (Verb == TEXT("scroll"))
	{
		// 96 px a press; the overlay clamps to the content (the bound here only keeps a long hold from running away)
		const int32 Dir = Args.Num() > 1 ? FCString::Atoi(*Args[1]) : 1;
		View.IssueScroll = FMath::Clamp(View.IssueScroll + (Dir < 0 ? -96.f : 96.f), 0.f, 6000.f);
	}
	else if (Verb == TEXT("tab"))
	{
		const int32 Was = View.IssueTab;
		View.IssueTab = Args.Num() > 1 && Args[1] == TEXT("-") ? 0 : Args.Num() > 1 && Args[1] == TEXT("+") ? 1 : FMath::Clamp(Args.Num() > 1 ? FCString::Atoi(*Args[1]) : 0, 0, 1);
		if (View.IssueTab != Was) { View.IssueScroll = 0.f; PlayUI(TEXT("UI_Tick")); }
	}
	else if (Verb == TEXT("filter"))
	{
		const FString D = Args.Num() > 1 ? Args[1] : FString(TEXT("+"));
		View.IssueFilter = D == TEXT("+") ? (View.IssueFilter + 1) % 4 : D == TEXT("-") ? (View.IssueFilter + 3) % 4 : FMath::Clamp(FCString::Atoi(*D), 0, 3);
		View.IssuesTotal = -1;      // TickIssues rebuilds the rows
		PlayUI(TEXT("UI_Tick"));
	}
	else if (Verb == TEXT("go"))
	{
		if (View.IssuesPhase == 0) Go();
	}
	else if (Verb == TEXT("next") || Verb == TEXT("prev"))
	{
		// in the list a step; at an issue (or on the way) the camera flies straight on to the next placed one
		const bool bAt = View.IssuesPhase > 0;
		if (N > 0 && Step(Verb == TEXT("next") ? 1 : -1, bAt))
		{
			PlayUI(TEXT("UI_Tick"));
			if (bAt) Go();
		}
	}
	else if (Verb == TEXT("snapshot"))
	{
		if (View.IssueSnapshot.IsValid()) { View.bIssueSnapshotLarge = !View.bIssueSnapshotLarge; PlayUI(View.bIssueSnapshotLarge ? TEXT("UI_Open") : TEXT("UI_Close")); }
		else { ShowToast(TEXT("No ACC snapshot for this issue")); PlayUI(TEXT("UI_Negative")); }
	}
	else if (Verb == TEXT("file") && Args.Num() > 1)
	{
		if (IConsoleVariable* V = IConsoleManager::Get().FindConsoleVariable(TEXT("lecg.Issues.File"))) V->Set(*Args[1]);
		F.NextPollAt = 0.0;
	}
	const FRow* R = View.IssueRows.IsValidIndex(View.IssueSel) ? &View.IssueRows[View.IssueSel] : nullptr;
	UE_LOG(LogCelestialIssues, Display, TEXT("lecg.Issues %s (%d args): on %d, phase %d, %d rows (%d total, %d unplaced), filter %s, sel %s '%s' placed %d, feed '%s' (%s), snapshot %d"),
		*Verb, Args.Num(), int32(View.bIssues), View.IssuesPhase, N, View.IssuesTotal, View.IssuesUnplaced, FilterName(View.IssueFilter), R ? *R->Number : TEXT("-"),
		R ? *R->Title : TEXT(""), R ? int32(R->bPlaced) : 0, *View.IssuesFeedLabel, *F.Source, int32(View.IssueSnapshot.IsValid()));
}

static FAutoConsoleCommand GSignInCommand(TEXT("lecg.SignIn"),
	TEXT("Autodesk sign-in: lecg.SignIn open | browser | close | out | status (logs a status line, never a secret)"),
	FConsoleCommandWithArgsDelegate::CreateLambda([](const TArray<FString>& Args)
	{
		if (!GEngine) return;
		for (const FWorldContext& Ctx : GEngine->GetWorldContexts())
		{
			UWorld* W = Ctx.World();
			if (!W || !W->IsGameWorld()) continue;
			if (UCelestialToolsSubsystem* T = W->GetSubsystem<UCelestialToolsSubsystem>()) { T->SignInCommand(Args); return; }
		}
	}));

static FAutoConsoleCommand GIssuesCommand(TEXT("lecg.Issues"),
	TEXT("ACC issues view: lecg.Issues on | off | up | down | filter [+|-|0-3] | go | next | prev | back | snapshot | scroll [1|-1] | tab [+|-|0|1] | file <json> | log"),
	FConsoleCommandWithArgsDelegate::CreateLambda([](const TArray<FString>& Args)
	{
		if (!GEngine) return;
		for (const FWorldContext& Ctx : GEngine->GetWorldContexts())
		{
			UWorld* W = Ctx.World();
			if (!W || !W->IsGameWorld()) continue;
			if (UCelestialToolsSubsystem* T = W->GetSubsystem<UCelestialToolsSubsystem>()) { T->IssuesCommand(Args); return; }
		}
	}));

// --- at an issue: orbit / zoom round the pin, and the x-ray. Pad: right stick orbits, L2 / R2 zoom, R3 back to ACC's view, Triangle x-ray. Keyboard / mouse: drag
// orbits, wheel zooms, R back, X x-ray. The issue's element (Datasmith metadata Element*IfcGUID = the pin's ifcGuid) keeps its
// materials and is outlined (stencil 1, M_LECG_HighlightOutline on the issue camera); with the x-ray on, every other model element
// turns into M_LECG_XrayClay - a wave out from the pin, a few hundred components a frame (a one-frame swap of thousands stalls).

namespace CelestialExplore
{
	FString MetaValue(const AActor* Actor, const TCHAR* Key);     // Datasmith (Revit) metadata, CelestialExplore.cpp
}

namespace CelestialIssues
{
	struct FXray
	{
		TWeakObjectPtr<const UObject> Owner;
		TWeakObjectPtr<UWorld> World;
		bool bIndexed = false;
		TMap<FString, TArray<TWeakObjectPtr<AActor>>> ByGuid;          // IFC GUID -> the level's actors carrying it
		TArray<TWeakObjectPtr<UMeshComponent>> Model;                  // every model mesh the x-ray may turn to clay
		TArray<TWeakObjectPtr<UMeshComponent>> Scatter;                // gravel, grass, planting: hidden in the x-ray (the references leave it out)
		TSet<TWeakObjectPtr<UMeshComponent>> Hidden;
		TArray<TWeakObjectPtr<AActor>> HiddenTiles;                    // terrain tiles and the site's Gaussian splat, hidden while the x-ray is on
		FString FocusGuid;
		TSet<TWeakObjectPtr<UPrimitiveComponent>> Focus;               // the issue's element (outlined, never clay)
		TMap<TWeakObjectPtr<UMeshComponent>, TArray<TObjectPtr<UMaterialInterface>>> Clay;      // components in clay: their own materials
		TArray<TPair<double, TWeakObjectPtr<UMeshComponent>>> Wave;    // pending changes, nearest last
		FVector WaveFrom = FVector::ZeroVector;
		TWeakObjectPtr<UMaterialInstanceDynamic> Mid;
		TWeakObjectPtr<UMaterialInstanceDynamic> FocusMid, InkMid;
		TMap<TWeakObjectPtr<UMeshComponent>, TArray<TObjectPtr<UMaterialInterface>>> FocusOrig;   // the element in solid colour: its own materials
		FString FocusWritten, PaperWritten;
		TWeakObjectPtr<UMaterialInterface> Outline;
		TSet<const UMaterialInterface*> Kept;                          // already in the subsystem's KeepAlive
		TMap<TWeakObjectPtr<UMeshComponent>, uint8> State;             // 1 clay (full x-ray), 2 cut twin + clay overlay (bubble), 3 system colour (bubble)
		// the bubble's reading of the model:
		// 1 shell (cut + frosted ghost), 2 structure (kept as it is), 3 MEP (whole, one colour per system)
		TMap<TWeakObjectPtr<UMeshComponent>, uint8> Kind;
		TMap<TWeakObjectPtr<UMeshComponent>, FLinearColor> SysColor;
		TMap<uint32, TWeakObjectPtr<UMaterialInstanceDynamic>> SysMids;
		// the bubble's acrylic (the clay as an overlay, its own look) and the section twins made at run time for materials the twin
		// table lacks (a test: "some things are cutting ... and other aren't")
		TWeakObjectPtr<UMaterialInstanceDynamic> AcrylicMid;
		FString AcrylicWritten;
		TMap<TWeakObjectPtr<UMaterialInterface>, TWeakObjectPtr<UMaterialInterface>> RuntimeTwins;
		TMap<FString, TWeakObjectPtr<UMaterialInterface>> TwinMasters;      // base material name -> its section twin master (null: none)
		TMap<FString, int32> TwinMisses;
		TSet<TWeakObjectPtr<UStaticMeshComponent>> NaniteOff;              // Nanite switched off while the acrylic overlay shows on them
		int32 TwinsMade = 0;
		bool bWaveLog = false;
		FVector BubbleC = FVector::ZeroVector;
		float BubbleR = 0.f;
		float BubbleFloor = -1.0e8f;   // the bubble cuts only above it (the floor the issue stands on stays)
		TWeakObjectPtr<AActor> BubbleActor;
		TWeakObjectPtr<UMaterialInstanceDynamic> BubbleMid;
		TWeakObjectPtr<UMaterialParameterCollection> Mpc;
		// the bubble's animation: 1 open (inflate with overshoot), 2 close (shrink
		// and pop, then realistic), 3 burst (swell past the building, then the full x-ray)
		int32 Anim = 0;
		double AnimT0 = 0.0;
		float AnimFromR = 0.f, AnimToR = 0.f;
		bool bSettleCue = false;
		// the standing view waits behind the fade: set at 0.2 s, then the fade in
		bool bEyePending = false;
		float EyeYaw = 0.f, EyePitch = 0.f, EyeDist = 0.f;
		FString LookWritten;
		// the camera's exposure in the issues view: 0 the level's own speeds, 1 held (the full x-ray; jumps are camera cuts,
		// in the overlay's black); the camera's own overrides kept to give back
		int32 ExposureState = 0;
		bool bFadeUsed = false;        // the bubble's opening fades through black (it moves the eye)
		bool bCutPending = false;
		float GrowFrom = 0.f;          // bubble <-> x-ray: the next opening grows (or shrinks) from this radius instead of 0      // leaving the full x-ray: a camera cut once its clay is gone (the exposure meets the real model)
		uint64 CutFrame = 0;           // a camera cut on this frame: two frames after a jump - the meter reads the frame before, so a cut
		                               // on the jump's own frame forced the old place's exposure (an issue-switch test: 2.5 s creep after a dip)
		// instanced scatter in the bubble (trees, shrubs, planting beds - one component spans the site): the instances in the sphere
		// shrink to nothing (state 5), their transforms kept to give back
		TMap<TWeakObjectPtr<UInstancedStaticMeshComponent>, TArray<TPair<int32, FTransform>>> HiddenInst;
		float SpeedUp = 0.f, SpeedDown = 0.f;
		bool bOverUp = false, bOverDown = false;
	};

	FXray& Xray(const UObject* Owner)
	{
		static FXray X;
		if (X.Owner.Get() != Owner)
		{
			X = FXray();
			X.Owner = Owner;
		}
		return X;
	}

	float BubbleBlack(const UObject* Owner)
	{
		const FXray& X = Xray(Owner);
		if ((X.Anim != 1 && X.Anim != 5) || !X.bFadeUsed) return 0.f;
		const float T = float(FApp::GetCurrentTime() - X.AnimT0);
		return T < 0.2f ? T / 0.2f : FMath::Clamp(1.f - (T - 0.2f) / 0.3f, 0.f, 1.f);
	}

	/** The camera's exposure in the issues view: the level walks at 3 / 1.5 EV/s, so a jump took ~4 s to adapt (xswitch1), and the full x-ray's hold carried
	 *  the last issue's exposure to the next. The jumps are now camera cuts - the engine forces the exposure to its target on a cut -
	 *  made while the overlay's black covers the screen: the camera's own fade was metered (black), the overlay's is not. Here only
	 *  the full x-ray's hold remains (its clay would re-meter the element): 0 the level's own speeds, 1 held. */
	void CutSoon(const UObject* Owner)
	{
		Xray(Owner).CutFrame = GFrameCounter + 2;
	}

	void TickIssueExposure(const UObject* Owner, UCameraComponent* Cam, bool bTaken, int32 Mode, APlayerCameraManager* PCM)
	{
		FXray& X = Xray(Owner);
		if (X.CutFrame > 0 && GFrameCounter >= X.CutFrame)
		{
			X.CutFrame = 0;
			if (PCM) PCM->SetGameCameraCutThisFrame();
		}
		(void)bTaken;
		(void)Mode;
		const int32 Want = 0;          // the x-ray is the bubble grown (2026-11-12): the scene stays real, no hold
		if (!Cam || Want == X.ExposureState) return;
		FPostProcessSettings& PP = Cam->PostProcessSettings;
		if (X.ExposureState == 0)
		{
			X.bOverUp = PP.bOverride_AutoExposureSpeedUp; X.SpeedUp = PP.AutoExposureSpeedUp;
			X.bOverDown = PP.bOverride_AutoExposureSpeedDown; X.SpeedDown = PP.AutoExposureSpeedDown;
		}
		if (Want == 0)
		{
			PP.bOverride_AutoExposureSpeedUp = X.bOverUp; PP.AutoExposureSpeedUp = X.SpeedUp;
			PP.bOverride_AutoExposureSpeedDown = X.bOverDown; PP.AutoExposureSpeedDown = X.SpeedDown;
		}
		else
		{
			PP.bOverride_AutoExposureSpeedUp = PP.bOverride_AutoExposureSpeedDown = true;
			PP.AutoExposureSpeedUp = PP.AutoExposureSpeedDown = 0.05f;
		}
		X.ExposureState = Want;
	}

	bool InList(const FString& Cat, std::initializer_list<const TCHAR*> L) { for (const TCHAR* S : L) if (Cat == S) return true; return false; }

	/** MEP colour by Revit System Classification (its first entry), else by category; false: not MEP. */
	bool SystemColor(const FString& Cat, const FString& Sys, const FString& Fab, FLinearColor& Out)
	{
		const bool bMep = InList(Cat, { TEXT("Ducts"), TEXT("Duct Fittings"), TEXT("Duct Accessories"), TEXT("Flex Ducts"), TEXT("MEP Fabrication Ductwork"),
			TEXT("Air Terminals"), TEXT("Pipes"), TEXT("Pipe Fittings"), TEXT("Pipe Accessories"), TEXT("Flex Pipes"), TEXT("MEP Fabrication Pipework"),
			TEXT("Sprinklers"), TEXT("Conduits"), TEXT("Conduit Fittings"), TEXT("Cable Trays"), TEXT("Cable Tray Fittings"), TEXT("Mechanical Equipment"),
			TEXT("Plumbing Fixtures"), TEXT("Electrical Equipment"), TEXT("Electrical Fixtures"), TEXT("Lighting Fixtures"), TEXT("Lighting Devices"),
			TEXT("Fire Alarm Devices"), TEXT("Data Devices"), TEXT("Communication Devices"), TEXT("Security Devices"), TEXT("MEP Fabrication Hangers") });
		if (!bMep) return false;
		// fabrication parts carry no System Classification: their service names the system (pilot, in Spanish: "2_HVAC: AIRE
		// INYECCION", "TUBERIAS HVAC: AGUA HELADA RETORNO", "3_Ventilacion: EXTRACCION SANITARIA" ...)
		const FString Fs = Fab.ToUpper();
		if (!Fs.IsEmpty())
		{
			auto Has = [&Fs](std::initializer_list<const TCHAR*> L) { for (const TCHAR* S : L) if (Fs.Contains(S)) return true; return false; };
			const bool bReturn = Has({ TEXT("RETORNO"), TEXT("RETURN") });
			if (Has({ TEXT("AGUA HELADA"), TEXT("CHILLED") })) { Out = bReturn ? FLinearColor(0.16f, 0.80f, 0.52f) : FLinearColor(0.08f, 0.72f, 0.96f); return true; }
			if (Has({ TEXT("AGUA CALIENTE"), TEXT("HOT WATER"), TEXT("HEATING") })) { Out = bReturn ? FLinearColor(0.98f, 0.55f, 0.15f) : FLinearColor(0.93f, 0.20f, 0.16f); return true; }
			if (Has({ TEXT("EXTRACC"), TEXT("EXHAUST") })) { Out = FLinearColor(0.62f, 0.45f, 0.95f); return true; }
			if (Has({ TEXT("PRESUR"), TEXT("PRESSUR") })) { Out = FLinearColor(0.95f, 0.38f, 0.70f); return true; }
			if (Has({ TEXT("NUEVO"), TEXT("OUTSIDE"), TEXT("FRESH") })) { Out = FLinearColor(0.42f, 0.84f, 0.34f); return true; }
			if (bReturn) { Out = FLinearColor(0.98f, 0.62f, 0.22f); return true; }
			if (Has({ TEXT("INYECC"), TEXT("SUPPLY"), TEXT("SUMINISTRO") })) { Out = FLinearColor(0.30f, 0.62f, 0.98f); return true; }
		}
		FString First = Sys;
		First.Split(TEXT(","), &First, nullptr);
		First.TrimStartAndEndInline();
		if (First == TEXT("Supply Air")) Out = FLinearColor(0.30f, 0.62f, 0.98f);
		else if (First == TEXT("Return Air")) Out = FLinearColor(0.98f, 0.62f, 0.22f);
		else if (First == TEXT("Exhaust Air")) Out = FLinearColor(0.62f, 0.48f, 0.92f);
		else if (First == TEXT("Hydronic Supply") || First == TEXT("Domestic Hot Water")) Out = FLinearColor(0.93f, 0.20f, 0.16f);
		else if (First == TEXT("Hydronic Return") || First == TEXT("Domestic Cold Water")) Out = FLinearColor(0.14f, 0.42f, 0.96f);
		else if (First == TEXT("Sanitary")) Out = FLinearColor(0.80f, 0.50f, 0.22f);       // waste reads apart from the white clay
		else if (First == TEXT("Vent")) Out = FLinearColor(0.55f, 0.76f, 0.42f);
		else if (First.StartsWith(TEXT("Fire Protection"))) Out = FLinearColor(0.80f, 0.06f, 0.08f);
		else if (First == TEXT("Power") || First == TEXT("Controls") || First == TEXT("Communication") || First == TEXT("Data")) Out = FLinearColor(0.98f, 0.82f, 0.18f);
		else if (InList(Cat, { TEXT("Conduits"), TEXT("Conduit Fittings"), TEXT("Cable Trays"), TEXT("Cable Tray Fittings"), TEXT("Electrical Equipment"),
			TEXT("Electrical Fixtures"), TEXT("Fire Alarm Devices"), TEXT("Data Devices"), TEXT("Communication Devices"), TEXT("Security Devices") })) Out = FLinearColor(0.98f, 0.82f, 0.18f);
		else if (InList(Cat, { TEXT("Lighting Fixtures"), TEXT("Lighting Devices") })) Out = FLinearColor(1.0f, 0.92f, 0.72f);
		else if (InList(Cat, { TEXT("Plumbing Fixtures") })) Out = FLinearColor(0.95f, 0.95f, 0.93f);
		else if (InList(Cat, { TEXT("Sprinklers") })) Out = FLinearColor(0.80f, 0.06f, 0.08f);
		else if (InList(Cat, { TEXT("Ducts"), TEXT("Duct Fittings"), TEXT("Duct Accessories"), TEXT("Flex Ducts"), TEXT("MEP Fabrication Ductwork"), TEXT("Air Terminals") }))
			Out = FLinearColor(0.58f, 0.72f, 0.86f);
		else Out = FLinearColor(0.78f, 0.80f, 0.83f);     // equipment, pipework without a system
		return true;
	}

	/** The bubble's reading of a component (cached): 1 shell, 2 structure, 3 MEP. */
	uint8 BubbleKind(FXray& X, UMeshComponent* C)
	{
		if (const uint8* K = X.Kind.Find(C)) return *K;
		const AActor* A = C->GetOwner();
		FString Cat = CelestialExplore::MetaValue(A, TEXT("Element*Category"));
		if (Cat.IsEmpty() && A)
		{
			for (const FName& T : A->Tags) { const FString S = T.ToString(); if (S.StartsWith(TEXT("LECG_Category="))) { Cat = S.Mid(14); break; } }
			if (Cat.IsEmpty() && A->ActorHasTag(TEXT("LECG_Structure"))) Cat = TEXT("Structural Framing");
		}
		uint8 K = 1;
		FLinearColor Col;
		if (InList(Cat, { TEXT("Structural Framing"), TEXT("Structural Columns"), TEXT("Columns"), TEXT("Structural Foundations"), TEXT("Structural Connections"),
			TEXT("Structural Trusses"), TEXT("Structural Beam Systems") })) K = 2;
		else if (SystemColor(Cat, CelestialExplore::MetaValue(A, TEXT("Element*System Classification")),
			CelestialExplore::MetaValue(A, TEXT("Element*Fabrication Service")), Col)) { K = 3; X.SysColor.Add(C, Col); }
		X.Kind.Add(C, K);
		return K;
	}

	/** The state a model mesh should be in: 0 its own materials, 1 clay (full x-ray), 2 section twin + clay overlay (shell touching the
	 *  bubble), 3 one system colour (MEP touching the bubble). Structure touching the bubble stays as it is. */
	uint8 XrayWant(FXray& X, int32 Mode, UMeshComponent* C)
	{
		if (!C || X.Focus.Contains(C) || Mode == 0) return 0;
		if (!FMath::SphereAABBIntersection(FSphere(X.BubbleC, X.BubbleR), C->Bounds.GetBox())) return 0;
		// every element but MEP reads the same -
		// cut, white acrylic in its place (structure too); MEP whole, in its system colour
		return BubbleKind(X, C) == 3 ? 3 : 2;
	}

	/** A scatter mesh in the bubble (issue #19: the roof's gravel bed hid the pipes under it): a plain static mesh touching the sphere
	 *  takes its section twins (state 4, no ghost); instanced scatter (grass, planting) stays - one component spans a whole lawn. */
	uint8 ScatterWant(const FXray& X, int32 Mode, UMeshComponent* C)
	{
		if (!C || Mode < 1 || !C->IsA<UStaticMeshComponent>()) return 0;
		if (!FMath::SphereAABBIntersection(FSphere(X.BubbleC, X.BubbleR), C->Bounds.GetBox())) return 0;
		// the trees, shrubs and planting beds of the site are
		// instanced - their instances in the sphere go (5); a plain gravel bed takes its section twins (4)
		return C->IsA<UInstancedStaticMeshComponent>() ? 5 : 4;
	}

	/** A segment S + D t (t in 0..Len, D unit) against a box: entry and exit distances (entry 0 when S is inside). */
	bool SegBox(const FBox& B, const FVector& S, const FVector& D, double Len, double& T0, double& T1)
	{
		T0 = 0.0;
		T1 = Len;
		for (int32 i = 0; i < 3; ++i)
		{
			if (FMath::Abs(D[i]) < 1.0e-9) { if (S[i] < B.Min[i] || S[i] > B.Max[i]) return false; continue; }
			const double Inv = 1.0 / D[i];
			double Ta = (B.Min[i] - S[i]) * Inv, Tb = (B.Max[i] - S[i]) * Inv;
			if (Ta > Tb) Swap(Ta, Tb);
			T0 = FMath::Max(T0, Ta);
			T1 = FMath::Min(T1, Tb);
			if (T0 > T1) return false;
		}
		return true;
	}

	/** The bubble's eye (2026-11-12: ACC's viewpoint inside the sphere; backing off along its line put the camera under
	 *  the floor - the model answers no traces; an eye in the unlit void between ceiling and roof saw black). Clearance is tested against
	 *  every thin or small model or gravel mesh's box (grown 15 cm) and a trace (the terrain tiles). For each direction from the element
	 *  (ACC's own first, then a grid round it) and distance (2.8 / 2.4 / 2.0 / 1.7 radii, or ACC's own eye):
	 *  - the radius grows to cut through whatever lies between the sphere and the eye (to the cover's face nearest the eye, + 40 cm, at
	 *    most 7 m): the reference's house in a bubble - a roof, a floor, a ceiling opened toward the viewer;
	 *  - the eye stands in a room or outdoors: inside no box, and the nearest large box under it is not a ceiling (a plenum);
	 *  Score: ACC's direction and elevation, 2.4 radii, the smaller bubble; ACC's own eye kept when it qualifies (+0.25).
	 *  Returns 1 ACC's eye kept, 2 on ACC's line, 3 round the bubble, 0 none (ACC's view and the base radius stay). */
	int32 BubbleEye(UWorld* W, const FXray& X, const FVector& AccEye, const AActor* Ignore, double TopZ, float& InOutR, FVector& OutDir, float& OutDist, int32& OutTested, bool& OutGlide)
	{
		OutTested = 0;
		OutGlide = true;
		if (!W || InOutR <= 0.f) return 0;
		const FVector C = X.BubbleC;
		const double R0 = InOutR, RMax = FMath::Max(700.0, R0);
		FVector A = AccEye - C;
		if (A.IsNearlyZero()) A = FVector(-1.0, 0.0, -0.6);
		const double AccDist = A.Size();
		const FVector DAcc = A.GetSafeNormal();
		const float AccElev = FMath::RadiansToDegrees(float(FMath::Asin(FMath::Clamp(DAcc.Z, -1.0, 1.0))));
		const float PrefElev = FMath::Clamp(AccElev, -45.f, 45.f);
		const float AccYaw = FMath::RadiansToDegrees(float(FMath::Atan2(DAcc.Y, DAcc.X)));
		const double Far = FMath::Max(RMax * 2.8 + 100.0, AccDist + 100.0);
		// a big volumetric box (a whole stair, a merged site part) would block every line: only thin or small meshes count
		TArray<FBox> Boxes;
		const FBox Reach(C - FVector(Far + 200.0, Far + 200.0, 4000.0), C + FVector(Far + 200.0, Far + 200.0, 4000.0));
		auto AddBox = [&](UMeshComponent* M)
		{
			if (!M || !M->IsVisible() || X.Focus.Contains(M)) return;
			const FBox B = M->Bounds.GetBox();
			const FVector Ex = B.GetExtent();
			if (!B.Intersect(Reach) || (Ex.GetMin() > 40.0 && Ex.GetMax() > 150.0)) return;      // thin or small only: a fat box (a curved wall,
			                                                                                     // a diagonal run) is mostly air
			Boxes.Add(B.ExpandBy(15.0));
		};
		for (const TWeakObjectPtr<UMeshComponent>& P : X.Model) AddBox(P.Get());
		for (const TWeakObjectPtr<UMeshComponent>& P : X.Scatter)
			if (UMeshComponent* M = P.Get()) if (M->IsA<UStaticMeshComponent>() && !M->IsA<UInstancedStaticMeshComponent>()) AddBox(M);
		FCollisionQueryParams Q(SCENE_QUERY_STAT(CelestialIssueBubbleEye), false);
		if (Ignore) Q.AddIgnoredActor(Ignore);
		for (const TWeakObjectPtr<UPrimitiveComponent>& P : X.Focus) if (const UPrimitiveComponent* FC = P.Get()) Q.AddIgnoredComponent(FC);
		// the eye's place (test 5: a box test let an eye into the unlit void between ceiling and roof): inside no box, and either in
		// a room of the zoning file 0.9-2.6 m over its floor, or outdoors - over the building's top, or off every building floor's outline.
		// Without a zoning file the boxes alone decide
		CelestialZoneData::Refresh(W);
		const TArray<CelestialZoneData::FLiteZone>& Zs = CelestialZoneData::Zones(W);
		auto Room = [&](const FVector& P)
		{
			for (const FBox& B : Boxes) if (B.IsInside(P)) return false;
			if (Zs.Num() == 0 || P.Z > TopZ + 50.0) return true;
			bool bFoot = false;
			for (const CelestialZoneData::FLiteZone& Z : Zs)
			{
				if (!Z.bInside || P.X < Z.Box.Min.X || P.X > Z.Box.Max.X || P.Y < Z.Box.Min.Y || P.Y > Z.Box.Max.Y) continue;
				bool bIn = false;
				for (const TArray<FVector>& Rg : Z.Rings)
					for (int32 i = 0, j = Rg.Num() - 1; i < Rg.Num(); j = i++)
						if ((Rg[i].Y > P.Y) != (Rg[j].Y > P.Y) && P.X < (Rg[j].X - Rg[i].X) * (P.Y - Rg[i].Y) / (Rg[j].Y - Rg[i].Y) + Rg[i].X) bIn = !bIn;
				if (!bIn) continue;
				bFoot = true;
				const double H = P.Z - Z.Z;
				if (H >= 90.0 && H <= 260.0) return true;
			}
			return !bFoot;
		};
		// one direction's line: every box it crosses (entry, exit from the centre)
		struct FHitSpan { double T0, T1; };
		auto Spans = [&](const FVector& D)
		{
			TArray<FHitSpan> Out;
			for (const FBox& B : Boxes)
			{
				double T0, T1;
				if (SegBox(B, C, D, Far, T0, T1)) Out.Add({ T0, T1 });
			}
			return Out;
		};
		// the radius that cuts through everything between the sphere and an eye K radii (or FixedDist) away; < 0: none within RMax
		auto Grow = [&](const TArray<FHitSpan>& H, double K, double FixedDist)
		{
			double R = R0;
			for (int32 It = 0; It < 8; ++It)
			{
				const double Dc = FixedDist > 0.0 ? FixedDist : K * R;
				double Need = 0.0;
				for (const FHitSpan& S : H) if (S.T1 > R + 1.0 && S.T0 < Dc + 50.0) Need = FMath::Max(Need, S.T1 + 40.0);
				if (Need <= 0.0) return (FixedDist > 0.0 && FixedDist < R * 1.5) ? -1.0 : R;
				R = Need;
				if (R > RMax) return -1.0;
			}
			return -1.0;
		};
		// 0. the standing view: an eye 1.6 m over the floor of the element's storey, 2.5 radii from the element, on ACC's bearing or the nearest
		//    bearing round it (30 degree steps) that sees the element across the room - the bubble growing a third at most; then the
		//    same with the bubble cutting through what is in between. Without storeys this pass is skipped
		{
			const TArray<double>& Lv = CelestialZoneData::Storeys(W);
			double Floor = -1.0e9;
			for (const double L : Lv) if (L <= C.Z + 30.0 && L > Floor) Floor = L;
			if (Floor < -1.0e8 && Lv.Num() > 0) { Floor = Lv[0]; for (const double L : Lv) Floor = FMath::Min(Floor, L); }
			if (Floor > -1.0e8)
			{
				const double Dz = Floor + 160.0 - C.Z;
				static const float Bear[] = { 0.f, 30.f, -30.f, 60.f, -60.f, 90.f, -90.f, 120.f, -120.f, 150.f, -150.f, 180.f };
				for (const double Grow2 : { 1.35, RMax / R0 })
					for (const float Off : Bear)
					{
						const double Dist = FMath::Max(R0 * 2.5, FMath::Abs(Dz) / 0.9);
						const double Dh = FMath::Sqrt(FMath::Max(0.0, Dist * Dist - Dz * Dz));
						const float Yw = FMath::DegreesToRadians(AccYaw + Off);
						const FVector P = C + FVector(FMath::Cos(Yw) * Dh, FMath::Sin(Yw) * Dh, Dz);
						const FVector D = (P - C).GetSafeNormal();
						++OutTested;
						const double R = Grow(Spans(D), 0.0, Dist);
						if (R < 0.0 || R > R0 * Grow2 + 1.0 || !Room(P)) continue;
						FHitResult H;
						if (W->SweepSingleByChannel(H, C + D * (R * 1.02), P + D * 50.0, FQuat::Identity, ECC_Visibility, FCollisionShape::MakeSphere(15.f), Q)) continue;
						InOutR = float(R);
						OutDir = D;
						OutDist = float(Dist);
						return 4;
					}
			}
		}
		struct FCand { FVector D; float K; float Base; bool bAcc; int32 Dir; };
		TArray<FCand> Cands;
		TArray<FVector> Dirs = { DAcc };
		static const float YawOff[] = { 0.f, 20.f, -20.f, 40.f, -40.f, 65.f, -65.f, 90.f, -90.f, 120.f, -120.f, 150.f, -150.f, 180.f };
		static const float Elevs[] = { -70.f, -55.f, -42.f, -30.f, -18.f, -6.f, 6.f, 18.f, 30.f, 42.f, 55.f, 70.f };
		for (const float Off : YawOff)
			for (const float E : Elevs)
			{
				const float Yw = FMath::DegreesToRadians(AccYaw + Off), El = FMath::DegreesToRadians(E);
				Dirs.Add(FVector(FMath::Cos(El) * FMath::Cos(Yw), FMath::Cos(El) * FMath::Sin(Yw), FMath::Sin(El)));
			}
		for (int32 i = 0; i < Dirs.Num(); ++i)
		{
			const FVector& D = Dirs[i];
			const float E = FMath::RadiansToDegrees(float(FMath::Asin(FMath::Clamp(D.Z, -1.0, 1.0))));
			const float Dir0 = float(FVector::DotProduct(D, DAcc)) - 0.6f * FMath::Abs(E - PrefElev) / 90.f;
			if (i == 0) Cands.Add({ D, 0.f, Dir0 + 0.25f, true, 0 });      // ACC's own eye
			for (const float K : { 2.8f, 2.4f, 2.0f, 1.7f }) Cands.Add({ D, K, Dir0 - 0.35f * FMath::Abs(K - 2.4f) / 0.7f, false, i });
		}
		Cands.Sort([](const FCand& L, const FCand& Rt) { return L.Base > Rt.Base; });
		TMap<int32, TArray<FHitSpan>> SpanCache;
		float Best = -1.0e9f;
		int32 How = 0;
		for (const FCand& Cd : Cands)
		{
			if (Cd.Base <= Best) break;                 // sorted: nothing below can win (the bubble's size only lowers a score)
			++OutTested;
			if (!SpanCache.Contains(Cd.Dir)) SpanCache.Add(Cd.Dir, Spans(Dirs[Cd.Dir]));
			const double R = Grow(SpanCache[Cd.Dir], Cd.K, Cd.bAcc ? AccDist : 0.0);
			if (R < 0.0) continue;
			const float Score = Cd.Base - 0.5f * float(R / R0 - 1.0);
			if (Score <= Best) continue;
			const double Dist = Cd.bAcc ? AccDist : Cd.K * R;
			const FVector P = C + Cd.D * Dist;
			if (!Room(P)) continue;
			FHitResult H;
			if (W->SweepSingleByChannel(H, C + Cd.D * (R * 1.02), P + Cd.D * 50.0, FQuat::Identity, ECC_Visibility, FCollisionShape::MakeSphere(15.f), Q)) continue;
			Best = Score;
			InOutR = float(R);
			OutDir = Cd.D;
			OutDist = float(Dist);
			How = Cd.bAcc ? 1 : Cd.Dir == 0 ? 2 : 3;
		}
		// the way there: a glide only when nothing lies between ACC's eye and the new one (issue #17: the glide from the office
		// down to the floor under it passed through the slab - a blur of floor for a third of a second); else a cut as the bubble opens
		if (How >= 2)
		{
			const FVector P = C + OutDir * double(OutDist);
			const FVector Seg = P - AccEye;
			const double Len = Seg.Size();
			if (Len > 1.0)
			{
				const FVector Dn = Seg / Len;
				for (const FBox& B : Boxes)
				{
					double T0, T1;
					if (SegBox(B, AccEye, Dn, Len, T0, T1)) { OutGlide = false; break; }
				}
			}
		}
		return How;
	}

	/** The bubble's skin: a unit sphere (radius 100 cm, scaled by the actor) built at run time - no engine mesh to cook. */
	AActor* SpawnBubbleSkin(UWorld* W, UMaterialInterface* Mat)
	{
		if (!W) return nullptr;
		FActorSpawnParameters P;
		P.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		P.ObjectFlags |= RF_Transient;
		AActor* A = W->SpawnActor<AActor>(AActor::StaticClass(), FTransform::Identity, P);
		if (!A) return nullptr;
		UProceduralMeshComponent* M = NewObject<UProceduralMeshComponent>(A, TEXT("LECG_IssueBubble"));
		A->SetRootComponent(M);
		M->RegisterComponent();
		TArray<FVector> V;
		TArray<int32> T;
		TArray<FVector> N;
		TArray<FVector2D> UV;
		const int32 Rings = 48, Segs = 96;
		for (int32 r = 0; r <= Rings; ++r)
		{
			const double Th = PI * r / Rings;
			for (int32 s = 0; s <= Segs; ++s)
			{
				const double Ph = 2.0 * PI * s / Segs;
				const FVector D(FMath::Sin(Th) * FMath::Cos(Ph), FMath::Sin(Th) * FMath::Sin(Ph), FMath::Cos(Th));
				V.Add(D * 100.0);
				N.Add(D);
				UV.Add(FVector2D(double(s) / Segs, double(r) / Rings));
			}
		}
		for (int32 r = 0; r < Rings; ++r)
		{
			for (int32 s = 0; s < Segs; ++s)
			{
				const int32 A0 = r * (Segs + 1) + s, B0 = A0 + Segs + 1;
				T.Append({ A0, B0, A0 + 1, A0 + 1, B0, B0 + 1 });
			}
		}
		M->CreateMeshSection(0, V, T, N, UV, TArray<FColor>(), TArray<FProcMeshTangent>(), false);
		if (Mat) M->SetMaterial(0, Mat);
		M->SetCastShadow(false);
		M->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		M->SetTranslucentSortPriority(50);
		return A;
	}

	/** 0 untouched, 1 clay, 2 scatter (hidden while the x-ray is on). */
	int32 XrayRole(const UStaticMeshComponent* C, const APawn* Pawn)
	{
		if (!C || !C->IsRegistered() || !C->IsVisible() || C->bHiddenInGame) return 0;
		const AActor* Owner = C->GetOwner();
		if (!Owner || Owner == Pawn || (Pawn && Owner->GetOwner() == Pawn) || Owner->IsHidden()) return 0;
		for (const UClass* K = Owner->GetClass(); K; K = K->GetSuperClass()) if (K->GetName().StartsWith(TEXT("Cesium"))) return 0;
		if (C->Bounds.SphereRadius >= 60000.0) return 0;     // terrain tiles, sky domes and the site ground stay whole
		// planting and instanced foliage / gravel: thousands of translucent blades would collapse the frame rate, and their texture
		// speckles the white diagram (test 2026-11-12) - hidden instead; instanced structure and category holders are model
		if (Owner->ActorHasTag(TEXT("LECG_Planting"))) return 2;
		if (C->IsA<UInstancedStaticMeshComponent>() && !Owner->ActorHasTag(TEXT("LECG_Structure"))
			&& !Owner->Tags.ContainsByPredicate([](const FName& T) { return T.ToString().StartsWith(TEXT("LECG_Category=")); })) return 2;
		// modelled ground cover - a gravel bed of tens of thousands of stones under 60 cm tall - reads as grey noise even in clay
		// (test 2026-11-12); the references leave it out: hidden like the scatter
		if (const UStaticMesh* SM = C->GetStaticMesh())
		{
			const FVector E = C->Bounds.BoxExtent;
			const double FootM2 = FMath::Max(1.0, 4.0 * E.X * E.Y / 10000.0);
			const int32 Tris = FMath::Max(SM->GetNumTriangles(0), SM->GetNumNaniteTriangles());
			if (E.Z < 30.0 && Tris > 3000 && Tris / FootM2 > 300.0) return 2;
		}
		return 1;
	}
}

namespace CelestialIssues
{
	/** lecg.Issues probe x y (test hook): what lies under a screen point - every primitive whose bounds the view ray crosses, nearest
	 *  first, with its owner, class, first material and what the x-ray does with it (diagnosis of the 2026-11-12 speckle patches). */
	void ProbeXray(UCelestialToolsSubsystem* Tools, APlayerController* PC, float SX, float SY)
	{
		const TArray<FString> Args = { TEXT("probe"), FString::SanitizeFloat(SX), FString::SanitizeFloat(SY) };

		// test hook: what lies under a screen point (x y in 0..1): every primitive whose bounds the view ray crosses, nearest first,
		// with its owner, class, first material and what the x-ray does with it (diagnosis of the 2026-11-12 speckle patches)
		FVector2D VS(1920.0, 1080.0);
		if (GEngine && GEngine->GameViewport) GEngine->GameViewport->GetViewportSize(VS);
		FVector O, D;
		if (PC->DeprojectScreenPositionToWorld(FCString::Atof(*Args[1]) * VS.X, FCString::Atof(*Args[2]) * VS.Y, O, D))
		{
			FXray& X = Xray(Tools);
			TArray<TPair<double, UPrimitiveComponent*>> Hits;
			for (TObjectIterator<UPrimitiveComponent> It; It; ++It)
			{
				UPrimitiveComponent* C = *It;
				if (C->GetWorld() != Tools->GetWorld() || !C->IsRegistered() || !C->IsVisible() || C->bHiddenInGame || (C->GetOwner() && C->GetOwner()->IsHidden())) continue;
				const FBox B = C->Bounds.GetBox();
				if (B.GetExtent().GetMax() > 5.0e6) continue;
				FVector HitP, HitN;
				float T = 0.f;
				if (!FMath::LineExtentBoxIntersection(B, O, O + D * 2.0e6, FVector::ZeroVector, HitP, HitN, T)) continue;
				Hits.Emplace(T * 2.0e6, C);
			}
			Hits.Sort([](const TPair<double, UPrimitiveComponent*>& A, const TPair<double, UPrimitiveComponent*>& B) { return A.Key < B.Key; });
			for (int32 i = 0; i < Hits.Num() && i < 12; ++i)
			{
				UPrimitiveComponent* C = Hits[i].Value;
				UMeshComponent* M = Cast<UMeshComponent>(C);
				const FString Role = M && X.Clay.Contains(M) ? TEXT("clay") : M && X.Hidden.Contains(M) ? TEXT("hidden") : X.Focus.Contains(C) ? TEXT("focus")
					: M && X.Model.Contains(M) ? TEXT("model") : M && X.Scatter.Contains(M) ? TEXT("scatter") : TEXT("untouched");
				UMaterialInterface* Mat = C->GetNumMaterials() > 0 ? C->GetMaterial(0) : nullptr;
				UE_LOG(LogCelestialIssues, Display, TEXT("probe %.1f m: %s %s (%s) material %s radius %.0f m"), Hits[i].Key / 100.0, *C->GetClass()->GetName(),
					C->GetOwner() ? *C->GetOwner()->GetName() : TEXT("-"), *Role, Mat ? *Mat->GetName() : TEXT("-"), C->Bounds.SphereRadius / 100.0);
			}
		}
		}
}

void UCelestialToolsSubsystem::TickIssueOrbit(APlayerController* PC, float DeltaTime)
{
	using namespace CelestialIssues;
	FFeed& F = Feed(this);
	UCameraComponent* Cam = F.Cam.Get();
	if (!PC || !Cam) return;
	const float RX = PadAnalog.FindRef(EKeys::Gamepad_RightX.GetFName()), RY = PadAnalog.FindRef(EKeys::Gamepad_RightY.GetFName());
	const float LT = PadAnalog.FindRef(EKeys::Gamepad_LeftTriggerAxis.GetFName()), RT = PadAnalog.FindRef(EKeys::Gamepad_RightTriggerAxis.GetFName());
	float DYaw = 0.f, DPitch = 0.f;
	double Zoom = 1.0;
	if (FMath::Abs(RX) > 0.15f || FMath::Abs(RY) > 0.15f)
	{
		DYaw += RX * 95.f * DeltaTime;
		DPitch -= RY * 70.f * DeltaTime;
	}
	if (RT > 0.1f || LT > 0.1f) Zoom *= FMath::Pow(2.0, double(LT - RT) * 1.4 * DeltaTime);
	// mouse: drag (left or right button) orbits, the wheel zooms (the sidebar scrolls with the D-pad / arrows)
	const FVector2D Drag = PendingMouseDelta;
	PendingMouseDelta = FVector2D::ZeroVector;
	if (PC->IsInputKeyDown(EKeys::LeftMouseButton) || PC->IsInputKeyDown(EKeys::RightMouseButton))
	{
		DYaw += float(Drag.X) * 0.25f;
		DPitch -= float(Drag.Y) * 0.2f;
	}
	if (!FMath::IsNearlyZero(PendingWheel)) { Zoom *= FMath::Pow(0.85, double(PendingWheel)); PendingWheel = 0.f; }
	const double NowO = FApp::GetCurrentTime();
	if (!FMath::IsNearlyZero(DYaw) || !FMath::IsNearlyZero(DPitch) || !FMath::IsNearlyEqual(Zoom, 1.0)) { F.OrbDriftUntil = 0.0; F.OrbAnimDist0 = 0.f; }     // the player takes over
	else if (NowO < F.OrbDriftUntil && F.bOrbit)
	{
		const float K = FMath::Min(1.f, float((F.OrbDriftUntil - NowO) / 2.8));         // 1 -> 0
		DYaw += F.OrbDriftSpeed * K * K * DeltaTime;
	}
	if (!F.bOrbit && FMath::IsNearlyZero(DYaw) && FMath::IsNearlyZero(DPitch) && FMath::IsNearlyEqual(Zoom, 1.0)) return;     // ACC's own view until touched
	if (F.OrbDistGoal > 0.f)
	{
		if (!FMath::IsNearlyEqual(Zoom, 1.0)) F.OrbDistGoal = 0.f;      // the player zooms: the goal gives way
		else
		{
			F.OrbDist = FMath::FInterpTo(F.OrbDist, F.OrbDistGoal, DeltaTime, 3.f);
			if (FMath::IsNearlyEqual(F.OrbDist, F.OrbDistGoal, 5.f)) F.OrbDistGoal = 0.f;
		}
	}
	F.bOrbit = true;
	View.bIssueOrbited = true;
	F.OrbYaw = FMath::UnwindDegrees(F.OrbYaw + DYaw);
	F.OrbPitch = FMath::Clamp(F.OrbPitch + DPitch, -85.f, 85.f);
	F.OrbDist = FMath::Clamp(float(F.OrbDist * Zoom), 120.f, 12000.f);
	const FRotator Rot(F.OrbPitch, F.OrbYaw, 0.f);
	Cam->SetWorldLocationAndRotation(F.OrbPivot - Rot.Vector() * double(F.OrbDist), Rot);
}

void UCelestialToolsSubsystem::SetIssueXray(bool bOn)
{
	SetIssueXrayMode(bOn ? 1 : 0);
}

void UCelestialToolsSubsystem::SetIssueXrayMode(int32 Mode)
{
	using namespace CelestialIssues;
	Mode = FMath::Clamp(Mode, 0, 2);
	FXray& X = Xray(this);
	if (View.IssueXrayMode == Mode && X.Anim == 0) return;
	const double Now = FApp::GetCurrentTime();
	// to realistic: the sphere shrinks, then realistic, then the camera goes back to ACC's view (TickIssueBubbleAnim 2, 5)
	if (View.IssueXrayMode >= 1 && Mode == 0 && X.BubbleR > 0.f)
	{
		X.bEyePending = false;
		X.bFadeUsed = false;
		X.Anim = 2;
		X.AnimT0 = Now;
		X.AnimFromR = X.BubbleR;
		X.AnimToR = 0.f;
		PlayUI(TEXT("UI_Close"), 0.5f);
		FCelestialDualSense::Get().Pulse(0.3f, 0.04f);
		return;
	}
	// bubble <-> x-ray: the same sphere grows (or shrinks) from where it is
	X.GrowFrom = View.IssueXrayMode >= 1 && Mode >= 1 ? X.BubbleR : 0.f;
	View.IssueXrayMode = Mode;
	View.bIssueXray = Mode > 0;
	RetargetIssueXray();       // the bubble mode starts its opening there (and again for each issue it moves to)
	if (Mode == 0) { PlayUI(TEXT("UI_Close"), 0.45f); FCelestialDualSense::Get().Pulse(0.25f, 0.04f); }
	if (Mode > 0 && View.IssueXrayElements == 0) ShowToast(TEXT("This issue's element is not in this model  ·  the pin marks it"));
	// the bubble's camera: RetargetIssueXray (BubbleEye) moves it with the opening, for this toggle and every issue reached in the mode
}

void UCelestialToolsSubsystem::RetargetIssueXray()
{
	using namespace CelestialIssues;
	FXray& X = Xray(this);
	FFeed& F = Feed(this);
	UWorld* W = GetWorld();
	if (!W) return;
	if (X.World.Get() != W) { X.World = W; X.bIndexed = false; X.ByGuid.Reset(); X.Model.Reset(); }
	const FRow* Sel = View.IssueRows.IsValidIndex(View.IssueSel) ? &View.IssueRows[View.IssueSel] : nullptr;
	const FString Guid = Sel && Sel->bPlaced ? Sel->IfcGuid : FString();
	if (!X.bIndexed)
	{
		// once per level: the IFC GUIDs on the level's actors, and the model meshes the x-ray may touch
		const double T0 = FPlatformTime::Seconds();
		APlayerController* PC = PlayerController();
		const APawn* Pawn = PC ? PC->GetPawn() : nullptr;
		for (TActorIterator<AActor> It(W); It; ++It)
		{
			const FString G = CelestialExplore::MetaValue(*It, TEXT("Element*IfcGUID"));
			if (!G.IsEmpty()) X.ByGuid.FindOrAdd(G).Add(*It);
		}
		for (TObjectIterator<UStaticMeshComponent> It; It; ++It)
		{
			if (It->GetWorld() != W) continue;
			const int32 Role = XrayRole(*It, Pawn);
			if (Role == 1) X.Model.Add(*It);
			else if (Role == 2) X.Scatter.Add(*It);
		}
		// other meshes (procedural gravel beds and planting, dynamic meshes, entourage people): hidden in the x-ray as well - they
		// are not static meshes, so the clay never reached them and their texture showed through it (test 2026-11-12)
		int32 Other = 0;
		for (TObjectIterator<UMeshComponent> It; It; ++It)
		{
			UMeshComponent* C = *It;
			if (C->GetWorld() != W || C->IsA<UStaticMeshComponent>() || !C->IsRegistered() || !C->IsVisible() || C->bHiddenInGame) continue;
			const AActor* Owner = C->GetOwner();
			if (!Owner || Owner == Pawn || (Pawn && Owner->GetOwner() == Pawn) || Owner->IsHidden()) continue;
			bool bCesium = false;
			for (const UClass* K = Owner->GetClass(); K && !bCesium; K = K->GetSuperClass()) bCesium = K->GetName().StartsWith(TEXT("Cesium"));
			if (bCesium || C->Bounds.SphereRadius >= 60000.0) continue;
			X.Scatter.Add(C);
			++Other;
		}
		UE_LOG(LogCelestialIssues, Display, TEXT("issues x-ray: %d scatter meshes hidden in the x-ray (%d of them not static meshes)"), X.Scatter.Num(), Other);
		X.bIndexed = true;
		UE_LOG(LogCelestialIssues, Display, TEXT("issues x-ray: indexed %d element GUIDs, %d model meshes in %.0f ms"), X.ByGuid.Num(), X.Model.Num(),
			(FPlatformTime::Seconds() - T0) * 1000.0);
	}
	// the issue's element: outlined; never clay. The old one gets its own materials back first
	for (TPair<TWeakObjectPtr<UMeshComponent>, TArray<TObjectPtr<UMaterialInterface>>>& E : X.FocusOrig)
	{
		if (UMeshComponent* C = E.Key.Get()) { for (int32 i = 0; i < E.Value.Num(); ++i) C->SetMaterial(i, E.Value[i]); C->SetTranslucentSortPriority(0); }
	}
	X.FocusOrig.Reset();
	for (const TWeakObjectPtr<UPrimitiveComponent>& P : X.Focus) if (UPrimitiveComponent* C = P.Get()) { C->SetRenderCustomDepth(false); C->SetCustomDepthStencilValue(0); }
	X.Focus.Reset();
	X.FocusGuid = Guid;
	if (const TArray<TWeakObjectPtr<AActor>>* Actors = Guid.IsEmpty() ? nullptr : X.ByGuid.Find(Guid))
	{
		for (const TWeakObjectPtr<AActor>& A : *Actors)
		{
			if (!A.IsValid()) continue;
			TArray<UPrimitiveComponent*> Prims;
			A->GetComponents<UPrimitiveComponent>(Prims);
			for (UPrimitiveComponent* C : Prims)
			{
				if (!C->IsA<UMeshComponent>()) continue;
				C->SetRenderCustomDepth(true);
				C->SetCustomDepthStencilValue(1);
				X.Focus.Add(C);
			}
		}
	}
	View.IssueXrayElements = Guid.IsEmpty() ? 0 : X.Focus.Num();
	// x-ray, solid focus (lecg.Issues.XrayFocus 1): the element in one colour, no depth test, drawn over every clay layer
	TArray<FString> FocusCfg;
	CVarIssuesXrayFocus.GetValueOnGameThread().ParseIntoArrayWS(FocusCfg);
	const bool bSolid = View.IssueXrayMode > 0 && (FocusCfg.Num() == 0 || FCString::Atoi(*FocusCfg[0]) != 0);
	if (bSolid && !X.FocusMid.IsValid())
	{
		if (UMaterialInterface* Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/LECG/Inspect/M_LECG_XrayFocus.M_LECG_XrayFocus")))
		{
			UMaterialInstanceDynamic* M = UMaterialInstanceDynamic::Create(Base, this);
			KeepAlive.Add(M);
			X.FocusMid = M;
			X.FocusWritten.Reset();
		}
	}
	if (bSolid && X.FocusMid.IsValid())
	{
		for (const TWeakObjectPtr<UPrimitiveComponent>& P : X.Focus)
		{
			UMeshComponent* C = Cast<UMeshComponent>(P.Get());
			if (!C || X.FocusOrig.Contains(C)) continue;
			TArray<TObjectPtr<UMaterialInterface>>& Orig = X.FocusOrig.Add(C);
			for (int32 i = 0; i < C->GetNumMaterials(); ++i)
			{
				UMaterialInterface* Mat = C->GetMaterial(i);
				Orig.Add(Mat);
				if (Mat && !X.Kept.Contains(Mat)) { X.Kept.Add(Mat); KeepAlive.Add(Mat); }
				C->SetMaterial(i, X.FocusMid.Get());
			}
			C->SetTranslucentSortPriority(100);
		}
	}
	// the post passes on the issue camera: the orange outline in the realistic view, ink and white paper in the x-ray
	if (UCameraComponent* Cam = F.Cam.Get())
	{
		if (!X.Outline.IsValid()) X.Outline = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/LECG/Inspect/M_LECG_HighlightOutline.M_LECG_HighlightOutline"));
		TArray<FWeightedBlendable>& B = Cam->PostProcessSettings.WeightedBlendables.Array;
		B.RemoveAll([&X](const FWeightedBlendable& Wb) { return Wb.Object == X.Outline.Get() || (X.InkMid.IsValid() && Wb.Object == X.InkMid.Get()); });
		if (X.Outline.IsValid() && X.Focus.Num() > 0) B.Add(FWeightedBlendable(1.f, X.Outline.Get()));
		// (the exposure: TickIssues' per-frame rule)
	}
	// the terrain tiles: the references stand the building on white paper; the photo ground showed through the clay as dark speckle
	// where the model has no ground of its own (test 2026-11-12). Hidden while the x-ray is on, shown again after
	// the bubble hides the site's Gaussian splat too: a 140 m point cloud of the real site that no material cut reaches (pilot
	// 2026-11-12, "elements not cutting inside that bubble" - the splat's blobs stood inside the sphere); the terrain tiles stay
	{
		const bool bSplat = View.IssueXrayMode >= 1;
		for (const TWeakObjectPtr<AActor>& A : X.HiddenTiles) if (AActor* T = A.Get()) T->SetActorHiddenInGame(false);
		X.HiddenTiles.Reset();
		if (bSplat)
		{
			for (TActorIterator<AActor> It(W); It; ++It)
			{
				// the terrain tiles and the Gaussian splat of the site (CesiumGaussianSplatSystemActor, a Niagara point cloud 236 m round:
				// lecg.Issues probe found it under the speckle, 2026-11-12)
				const FString Cls = It->GetClass()->GetName();
				if (It->IsHidden() || !Cls.Contains(TEXT("GaussianSplat"))) continue;
				It->SetActorHiddenInGame(true);
				X.HiddenTiles.Add(*It);
			}
		}
	}
	// the bubble (mode 1): a sphere round the issue's element (or its pin) - inside it every material's section twin cuts the model
	// away (MPC Bubble) and the clay overlay ghosts it; outside it the model stays real; a soap-film skin marks the sphere
	{
		FBox FocusBox(ForceInit);
		for (const TWeakObjectPtr<UPrimitiveComponent>& P : X.Focus) if (const UPrimitiveComponent* C = P.Get()) FocusBox += C->Bounds.GetBox();
		TArray<FString> Bc;
		CVarIssuesBubble.GetValueOnGameThread().ParseIntoArrayWS(Bc);
		const float Fixed = Bc.Num() > 0 ? FCString::Atof(*Bc[0]) : 0.f;
		X.BubbleC = FocusBox.IsValid ? FocusBox.GetCenter() : (Sel && Sel->bPlaced ? Sel->Pin : F.OrbPivot);
		// room scale (test 2: a 4 m sphere round a ceiling diffuser filled the room and left the camera no place outside it)
		X.BubbleR = Fixed > 0.f ? Fixed : FocusBox.IsValid ? FMath::Clamp(float(FocusBox.GetExtent().Size()) * 1.1f + 130.f, 170.f, 900.f) : 250.f;
		// the x-ray is the same bubble, about three times
		// as big - the house-in-a-bubble view of the reference - instead of the white clay over the whole model
		if (View.IssueXrayMode == 2 && Fixed <= 0.f) X.BubbleR = FMath::Clamp(X.BubbleR * 3.f, 600.f, 1500.f);
		// the floor: the first upward-facing surface below the bubble's centre that is not the issue's element (ground, slab, roof
		// below); 3 cm over it, so the surface itself stays. None found: the whole sphere is cut
		X.BubbleFloor = -1.0e8f;
		{
			TArray<FHitResult> Hits;
			FCollisionQueryParams Q(SCENE_QUERY_STAT(CelestialIssueBubbleFloor), true);
			if (APlayerController* PCf = PlayerController()) Q.AddIgnoredActor(PCf->GetPawn());
			const FVector From = X.BubbleC + FVector(0.0, 0.0, 30.0), To = X.BubbleC - FVector(0.0, 0.0, double(X.BubbleR));
			W->LineTraceMultiByChannel(Hits, From, To, ECC_Visibility, Q);
			if (Hits.Num() == 0) { FHitResult H; if (W->LineTraceSingleByChannel(H, From, To, ECC_Visibility, Q)) Hits.Add(H); }
			// test 1: a duct top 3 cm under the centre became the "floor" and nothing below it was cut. The floor is the ground
			// only (the building's base level or below): ceilings and upper slabs are cut, the ground never is (no pit under the model)
			const FBox Bld = BuildingBounds();
			const double GroundZ = Bld.IsValid ? Bld.Min.Z + 150.0 : -1.0e9;
			for (const FHitResult& H : Hits)
			{
				if (X.Focus.Contains(H.GetComponent()) || H.ImpactNormal.Z < 0.7 || H.ImpactPoint.Z > GroundZ) continue;
				X.BubbleFloor = float(H.ImpactPoint.Z) + 3.f;
				break;
			}
		}
		if (!X.Mpc.IsValid()) X.Mpc = LoadObject<UMaterialParameterCollection>(nullptr, TEXT("/Game/LECG/Section/MPC_LECG_Section.MPC_LECG_Section"));
		if (UMaterialParameterCollection* MpcF = X.Mpc.Get()) UKismetMaterialLibrary::SetScalarParameterValue(W, MpcF, TEXT("BubbleFloor"), X.BubbleFloor);
		if (UMaterialParameterCollection* Mpc = X.Mpc.Get())
		{
			const bool bBubble = View.IssueXrayMode >= 1;
			// the opening starts at radius ~0 (a zero radius would switch the cut off); TickIssueXray grows it
			UKismetMaterialLibrary::SetVectorParameterValue(W, Mpc, TEXT("Bubble"),
				bBubble ? FLinearColor(float(X.BubbleC.X), float(X.BubbleC.Y), float(X.BubbleC.Z), 0.01f) : FLinearColor(0.f, 0.f, 0.f, 0.f));
		}
		if (View.IssueXrayMode >= 1)
		{
			// the opening: fade out 0.2 s, the eye moves to the standing view, fade in
			// 0.3 s, the sphere grows 0.6 s (ease-out); then still - the player orbits and zooms (TickIssueBubbleAnim)
			X.Anim = 1;
			X.AnimT0 = FApp::GetCurrentTime();
			X.AnimFromR = X.GrowFrom;          // bubble <-> x-ray: from the sphere as it is
			X.GrowFrom = 0.f;
			X.AnimToR = X.BubbleR;
			X.bSettleCue = false;
			X.bEyePending = false;
			X.bFadeUsed = false;
			PlayUI(TEXT("UI_Whoosh"), 0.4f);
			FCelestialDualSense::Get().Pulse(0.3f, 0.05f);
			UCameraComponent* Cam = F.Cam.Get();
			if (F.bTaken && Cam)
			{
				const FVector Eye = Cam->GetComponentLocation();
				APlayerController* PCe = PlayerController();
				FVector Dir = FVector::ZeroVector;
				float Dist = 0.f;
				int32 Tested = 0;
				const float R0Base = X.BubbleR;
				const FBox Bld = BuildingBounds();
				bool bGlide = true;
				const int32 How = BubbleEye(W, X, Eye, PCe ? PCe->GetPawn() : nullptr, Bld.IsValid ? Bld.Max.Z : 1.0e9, X.BubbleR, Dir, Dist, Tested, bGlide);
				X.AnimToR = X.BubbleR;
				if (X.AnimFromR > X.AnimToR * 2.f) X.AnimFromR = X.AnimToR * 2.f;
				const FVector ToC = X.BubbleC - Eye;
				const FRotator R0 = ToC.Rotation();
				F.OrbPivot = X.BubbleC;
				F.OrbYaw = float(R0.Yaw);
				F.OrbPitch = float(R0.Pitch);
				F.OrbDist = FMath::Max(120.f, float(ToC.Size()));
				F.OrbDistGoal = 0.f;
				F.OrbAnimDist0 = 0.f;
				F.OrbDriftUntil = 0.0;
				F.OrbDriftSpeed = 0.f;
				F.bOrbit = true;
				View.bIssueOrbited = true;
				if (How > 0)
				{
					const FRotator R1 = (-Dir).Rotation();
					X.EyeYaw = float(R1.Yaw);
					X.EyePitch = float(R1.Pitch);
					X.EyeDist = Dist;
					X.bEyePending = true;
					X.bFadeUsed = true;                    // the overlay's black (BubbleBlack), not the camera's fade: the meter reads the scene
				}
				static const TCHAR* Hows[] = { TEXT("none clear, ACC view kept"), TEXT("ACC eye kept"), TEXT("along ACC's line"), TEXT("round the bubble"), TEXT("standing view") };
				UE_LOG(LogCelestialIssues, Display, TEXT("issues bubble eye: %s, %.1f m (%.1f radii) yaw %.0f pitch %.0f, from ACC at %.1f m, radius %.1f -> %.1f m, %d tested"),
					Hows[FMath::Clamp(How, 0, 4)], X.EyeDist / 100.0, X.EyeDist / FMath::Max(1.f, X.BubbleR), X.EyeYaw, X.EyePitch, ToC.Size() / 100.0,
					R0Base / 100.0, X.BubbleR / 100.0, Tested);
			}
		}
		if (View.IssueXrayMode >= 1)
		{
			if (!X.BubbleMid.IsValid())
			{
				if (UMaterialInterface* Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/LECG/Inspect/M_LECG_XrayBubble.M_LECG_XrayBubble")))
				{
					UMaterialInstanceDynamic* M = UMaterialInstanceDynamic::Create(Base, this);
					KeepAlive.Add(M);
					X.BubbleMid = M;
				}
			}
			if (UMaterialInstanceDynamic* BM = X.BubbleMid.Get()) BM->SetScalarParameterValue(TEXT("Rim"), Bc.Num() > 1 ? FCString::Atof(*Bc[1]) : 1.f);
			if (!X.BubbleActor.IsValid()) X.BubbleActor = SpawnBubbleSkin(W, X.BubbleMid.Get());
			if (AActor* A = X.BubbleActor.Get())
			{
				A->SetActorLocation(X.BubbleC);
				A->SetActorScale3D(FVector(FMath::Max(0.001f, (X.Anim == 1 ? X.AnimFromR : X.BubbleR) / 100.f)));
				A->SetActorHiddenInGame(false);
			}
		}
		else if (AActor* A = X.BubbleActor.Get()) A->SetActorHiddenInGame(true);
	}
	// the wave: every model mesh whose state differs from what it should be, nearest the pin first
	X.WaveFrom = X.BubbleC;
	X.Wave.Reset();
	for (const TWeakObjectPtr<UMeshComponent>& P : X.Model)
	{
		UMeshComponent* C = P.Get();
		if (C && XrayWant(X, View.IssueXrayMode, C) != X.State.FindRef(C)) X.Wave.Emplace(FVector::Dist(C->Bounds.Origin, X.WaveFrom), P);
	}
	for (const TWeakObjectPtr<UMeshComponent>& P : X.Scatter)
	{
		UMeshComponent* C = P.Get();
		if (C && !X.Focus.Contains(C) && (X.Hidden.Contains(C) || ScatterWant(X, View.IssueXrayMode, C) != X.State.FindRef(C)))
			X.Wave.Emplace(FVector::Dist(C->Bounds.Origin, X.WaveFrom), P);
	}
	X.Wave.Sort([](const TPair<double, TWeakObjectPtr<UMeshComponent>>& A, const TPair<double, TWeakObjectPtr<UMeshComponent>>& B) { return A.Key > B.Key; });
	X.bWaveLog = View.IssueXrayMode >= 1;
	static const TCHAR* ModeNames[] = { TEXT("realistic"), TEXT("bubble"), TEXT("full") };
	UE_LOG(LogCelestialIssues, Display, TEXT("issues x-ray %s: element %s (%d components), %d meshes to change, bubble %.1f m at %s, floor z %.2f m"),
		ModeNames[FMath::Clamp(View.IssueXrayMode, 0, 2)], Guid.IsEmpty() ? TEXT("-") : *Guid, X.Focus.Num(), X.Wave.Num(), X.BubbleR / 100.0,
		*X.BubbleC.ToCompactString(), X.BubbleFloor > -1.0e7f ? X.BubbleFloor / 100.0 : -1.0);
}

UMaterialInstanceDynamic* UCelestialToolsSubsystem::SystemMid(const FLinearColor& Color)
{
	using namespace CelestialIssues;
	FXray& X = Xray(this);
	const uint32 Key = Color.ToFColor(false).DWColor();
	if (UMaterialInstanceDynamic* M = X.SysMids.FindRef(Key).Get()) return M;
	UMaterialInterface* Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/LECG/Inspect/M_LECG_XraySystem.M_LECG_XraySystem"));
	if (!Base) return nullptr;
	UMaterialInstanceDynamic* M = UMaterialInstanceDynamic::Create(Base, this);
	M->SetVectorParameterValue(TEXT("Color"), Color);
	M->SetScalarParameterValue(TEXT("Glow"), 0.18f);      // at rest: the systems read in an unlit plenum (test 3: grey ducts)
	KeepAlive.Add(M);
	X.SysMids.Add(Key, M);
	return M;
}

void UCelestialToolsSubsystem::TickIssueXray()
{
	using namespace CelestialIssues;
	FXray& X = Xray(this);
	if (X.Wave.Num() == 0 && View.IssueXrayMode == 0 && X.Anim == 0) return;
	// the clay's look (lecg.Issues.XrayLook: face, edge, flat, brightness)
	if (!X.Mid.IsValid())
	{
		if (UMaterialInterface* Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/LECG/Inspect/M_LECG_XrayClay.M_LECG_XrayClay")))
		{
			UMaterialInstanceDynamic* M = UMaterialInstanceDynamic::Create(Base, this);
			KeepAlive.Add(M);
			X.Mid = M;
			X.LookWritten.Reset();
		}
	}
	UMaterialInstanceDynamic* Mid = X.Mid.Get();
	if (!Mid) return;
	if (!X.AcrylicMid.IsValid())
	{
		if (UMaterialInterface* Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/LECG/Inspect/M_LECG_XrayClay.M_LECG_XrayClay")))
		{
			UMaterialInstanceDynamic* M = UMaterialInstanceDynamic::Create(Base, this);
			M->SetScalarParameterValue(TEXT("Reveal"), 1.f);
			KeepAlive.Add(M);
			X.AcrylicMid = M;
			X.AcrylicWritten.Reset();
		}
	}
	if (UMaterialInstanceDynamic* AM = X.AcrylicMid.Get())
	{
		const FString Al = CVarIssuesBubbleLook.GetValueOnGameThread();
		if (Al != X.AcrylicWritten)
		{
			TArray<FString> V;
			Al.ParseIntoArrayWS(V);
			static const TCHAR* Names[] = { TEXT("Face"), TEXT("Edge"), TEXT("Flat"), TEXT("Bright") };
			for (int32 i = 0; i < 4 && i < V.Num(); ++i) AM->SetScalarParameterValue(Names[i], FCString::Atof(*V[i]));
			X.AcrylicWritten = Al;
		}
	}
	// a material's section twin: the table's, else one made here from its master's twin with the original's parameter values
	// (static switches stay at the master's defaults); none when the master has no twin (logged once the wave is done)
	auto TwinFor = [&](UMaterialInterface* Mat) -> UMaterialInterface*
	{
		if (!Mat) return nullptr;
		if (UMaterialInterface* T = SectionTwinOf(Mat)) return T;
		if (const TWeakObjectPtr<UMaterialInterface>* Done = X.RuntimeTwins.Find(Mat)) return Done->Get();
		UMaterialInterface* Made = nullptr;
		if (const UMaterial* Base = Mat->GetBaseMaterial())
		{
			const FString N = Base->GetName();
			if (N.EndsWith(TEXT("_LECGSection"))) return Mat;          // already a twin
			if (!X.TwinMasters.Contains(N))
			{
				const FString Path = FString::Printf(TEXT("/Game/LECG/Section/%s_LECGSection.%s_LECGSection"), *N, *N);
				X.TwinMasters.Add(N, LoadObject<UMaterialInterface>(nullptr, *Path, nullptr, LOAD_NoWarn | LOAD_Quiet));
			}
			if (UMaterialInterface* Master = X.TwinMasters.FindRef(N).Get())
			{
				UMaterialInstanceDynamic* D = UMaterialInstanceDynamic::Create(Master, this);
				D->CopyMaterialUniformParameters(Mat);
				KeepAlive.Add(D);
				Made = D;
				++X.TwinsMade;
			}
			else X.TwinMisses.FindOrAdd(N)++;
		}
		X.RuntimeTwins.Add(Mat, Made);
		return Made;
	};
	const FString Look = CVarIssuesXrayLook.GetValueOnGameThread();
	if (Look != X.LookWritten)
	{
		TArray<FString> V;
		Look.ParseIntoArrayWS(V);
		static const TCHAR* Names[] = { TEXT("Face"), TEXT("Edge"), TEXT("Flat"), TEXT("Bright") };
		for (int32 i = 0; i < 4 && i < V.Num(); ++i) Mid->SetScalarParameterValue(Names[i], FCString::Atof(*V[i]));
		X.LookWritten = Look;
	}
	if (UMaterialInstanceDynamic* FM = X.FocusMid.Get())
	{
		const FString Fc = CVarIssuesXrayFocus.GetValueOnGameThread();
		if (Fc != X.FocusWritten)
		{
			TArray<FString> V;
			Fc.ParseIntoArrayWS(V);
			if (V.Num() >= 4) FM->SetVectorParameterValue(TEXT("Color"), FLinearColor(FCString::Atof(*V[1]), FCString::Atof(*V[2]), FCString::Atof(*V[3]), 1.f));
			X.FocusWritten = Fc;
		}
	}
	if (UMaterialInstanceDynamic* IM = X.InkMid.Get())
	{
		const FString Pc = CVarIssuesXrayPaper.GetValueOnGameThread();
		if (Pc != X.PaperWritten)
		{
			TArray<FString> V;
			Pc.ParseIntoArrayWS(V);
			if (V.Num() >= 1) IM->SetScalarParameterValue(TEXT("Paper"), FCString::Atof(*V[0]));
			if (V.Num() >= 2) IM->SetScalarParameterValue(TEXT("Ink"), FCString::Atof(*V[1]));
			X.PaperWritten = Pc;
		}
	}
	TickIssueBubbleAnim();
	if (X.Wave.Num() == 0 && X.bCutPending)
	{
		X.bCutPending = false;
		CutSoon(this);
	}
	if (X.Wave.Num() == 0 && X.bWaveLog)
	{
		X.bWaveLog = false;
		FString Miss;
		for (const TPair<FString, int32>& E : X.TwinMisses) Miss += FString::Printf(TEXT(" %s x%d"), *E.Key, E.Value);
		UE_LOG(LogCelestialIssues, Display, TEXT("issues bubble twins: %d made at run time, masters without a twin:%s; %d meshes off Nanite for the acrylic"),
			X.TwinsMade, Miss.IsEmpty() ? TEXT(" none") : *Miss, X.NaniteOff.Num());
		// what the bubble left whole: every visible primitive
		// whose bounds meet the sphere and that is neither changed, the issue's element nor the bubble itself
		int32 Whole = 0;
		TMap<FString, int32> ByKind;
		for (TObjectIterator<UPrimitiveComponent> It; It; ++It)
		{
			UPrimitiveComponent* C = *It;
			if (C->GetWorld() != GetWorld() || !C->IsRegistered() || !C->IsVisible() || C->bHiddenInGame) continue;
			const AActor* Owner = C->GetOwner();
			if (!Owner || Owner->IsHidden() || Owner == X.BubbleActor.Get() || X.Focus.Contains(C)) continue;
			if (C->Bounds.SphereRadius > 50000.0 || !FMath::SphereAABBIntersection(FSphere(X.BubbleC, X.BubbleR), C->Bounds.GetBox())) continue;
			UMeshComponent* M = Cast<UMeshComponent>(C);
			if (M && X.State.FindRef(M) != 0) continue;
			const FString Role = M && X.Model.Contains(M) ? TEXT("model") : M && X.Scatter.Contains(M) ? TEXT("scatter") : TEXT("other");
			const FString Cat = CelestialExplore::MetaValue(Owner, TEXT("Element*Category"));
			UMaterialInterface* Mat = C->GetNumMaterials() > 0 ? C->GetMaterial(0) : nullptr;
			const FString Key = FString::Printf(TEXT("%s %s [%s] %s"), *C->GetClass()->GetName(), *Role, Cat.IsEmpty() ? TEXT("-") : *Cat,
				Mat ? *Mat->GetName() : TEXT("-"));
			if (ByKind.FindOrAdd(Key)++ == 0 && Whole < 30)
				UE_LOG(LogCelestialIssues, Display, TEXT("issues bubble whole: %s owner %s tags %d"), *Key, *Owner->GetName(), Owner->Tags.Num());
			++Whole;
		}
		UE_LOG(LogCelestialIssues, Display, TEXT("issues bubble whole: %d primitives in the sphere left whole, %d kinds"), Whole, ByKind.Num());
	}
	// a few hundred components a frame, nearest the pin first
	int32 Budget = 350;
	while (X.Wave.Num() > 0 && Budget-- > 0)
	{
		UMeshComponent* C = X.Wave.Last().Value.Get();
		X.Wave.Pop(EAllowShrinking::No);
		if (!C) continue;
		if (X.Scatter.Contains(C) && !X.Focus.Contains(C))
		{
			// scatter: hidden in the full x-ray, shown again after
			const bool bHide = false;          // (the clay x-ray hid the scatter; the bubble cuts it instead)
			if (bHide != X.Hidden.Contains(C)) { C->SetVisibility(!bHide); if (bHide) X.Hidden.Add(C); else X.Hidden.Remove(C); }
			const uint8 WantS = ScatterWant(X, View.IssueXrayMode, C), CurS = X.State.FindRef(C);
			if (WantS != CurS)
			{
				if (TArray<TObjectPtr<UMaterialInterface>>* Orig = X.Clay.Find(C)) for (int32 i = 0; i < Orig->Num(); ++i) C->SetMaterial(i, (*Orig)[i]);
				if (UInstancedStaticMeshComponent* Ism = Cast<UInstancedStaticMeshComponent>(C))
					if (TArray<TPair<int32, FTransform>>* Kept = X.HiddenInst.Find(Ism))
					{
						for (const TPair<int32, FTransform>& E : *Kept) Ism->UpdateInstanceTransform(E.Key, E.Value, true, false, true);
						Ism->MarkRenderStateDirty();
						X.HiddenInst.Remove(Ism);
					}
				X.Clay.Remove(C);
				X.State.Remove(C);
				if (WantS == 5)
				{
					// the instances whose bounds meet the sphere shrink to a point where they stand
					UInstancedStaticMeshComponent* Ism = Cast<UInstancedStaticMeshComponent>(C);
					const UStaticMesh* SM = Ism ? Ism->GetStaticMesh() : nullptr;
					if (Ism && SM)
					{
						const FBoxSphereBounds MB = SM->GetBounds();
						TArray<TPair<int32, FTransform>>& Kept = X.HiddenInst.FindOrAdd(Ism);
						for (int32 i = 0; i < Ism->GetInstanceCount(); ++i)
						{
							FTransform T;
							if (!Ism->GetInstanceTransform(i, T, true)) continue;
							const FVector Ctr = T.TransformPosition(MB.Origin);
							const double Rad = MB.SphereRadius * T.GetMaximumAxisScale();
							if (FVector::Dist(Ctr, X.BubbleC) > double(X.BubbleR) + Rad) continue;
							Kept.Emplace(i, T);
							FTransform Gone = T;
							Gone.SetScale3D(FVector(0.0001));
							Ism->UpdateInstanceTransform(i, Gone, true, false, true);
						}
						Ism->MarkRenderStateDirty();
						X.State.Add(C, 5);
					}
				}
				else if (WantS != 0)
				{
					TArray<TObjectPtr<UMaterialInterface>>& Orig = X.Clay.Add(C);
					for (int32 i = 0; i < C->GetNumMaterials(); ++i)
					{
						UMaterialInterface* Mat = C->GetMaterial(i);
						Orig.Add(Mat);
						if (Mat && !X.Kept.Contains(Mat)) { X.Kept.Add(Mat); KeepAlive.Add(Mat); }
						if (UMaterialInterface* Twin = TwinFor(Mat)) C->SetMaterial(i, Twin);
					}
					X.State.Add(C, WantS);
				}
			}
			continue;
		}
		const uint8 Want = XrayWant(X, View.IssueXrayMode, C);
		const uint8 Cur = X.State.FindRef(C);
		if (Want == Cur) continue;
		if (Cur != 0)
		{
			// back to the component's own materials first
			if (TArray<TObjectPtr<UMaterialInterface>>* Orig = X.Clay.Find(C)) for (int32 i = 0; i < Orig->Num(); ++i) C->SetMaterial(i, (*Orig)[i]);
			C->SetOverlayMaterial(nullptr);
			C->SetRenderCustomDepth(false);
			C->SetCustomDepthStencilValue(0);
			if (UStaticMeshComponent* SMC = Cast<UStaticMeshComponent>(C); SMC && X.NaniteOff.Remove(SMC) > 0) SMC->SetForceDisableNanite(false);
			X.Clay.Remove(C);
			X.State.Remove(C);
		}
		if (Want != 0)
		{
			TArray<TObjectPtr<UMaterialInterface>>& Orig = X.Clay.Add(C);
			for (int32 i = 0; i < C->GetNumMaterials(); ++i)
			{
				UMaterialInterface* Mat = C->GetMaterial(i);
				Orig.Add(Mat);
				if (Mat && !X.Kept.Contains(Mat)) { X.Kept.Add(Mat); KeepAlive.Add(Mat); }     // swapped out of every component: kept from the GC
				if (Want == 1) C->SetMaterial(i, Mid);
				else if (Want == 3) { if (UMaterialInstanceDynamic* SM = SystemMid(X.SysColor.FindRef(C))) C->SetMaterial(i, SM); }
				else if (UMaterialInterface* Twin = TwinFor(Mat)) C->SetMaterial(i, Twin);   // the bubble: the twin cuts inside the sphere
			}
			if (Want == 1)
			{
				C->SetRenderCustomDepth(true);          // stencil 2: the ink pass draws the clay's front edges
				C->SetCustomDepthStencilValue(2);
			}
			else if (Want == 2)
			{
				// white acrylic inside the sphere only (the clay reads MPC Bubble). Nanite draws no translucent overlay (issue #17,
				// 2026-11-12: its cut Nanite walls showed none): the fallback mesh while ghosted, Nanite again when restored
				if (UStaticMeshComponent* SMC = Cast<UStaticMeshComponent>(C))
					if (!SMC->IsForceDisableNanite() && SMC->GetStaticMesh() && SMC->GetStaticMesh()->HasValidNaniteData())
					{
						SMC->SetForceDisableNanite(true);
						X.NaniteOff.Add(SMC);
					}
				C->SetOverlayMaterial(X.AcrylicMid.Get());
			}
			X.State.Add(C, Want);
		}
	}
}

void UCelestialToolsSubsystem::ClearIssueXray(bool bImmediate)
{
	using namespace CelestialIssues;
	FXray& X = Xray(this);
	const bool bWasOn = View.bIssueXray;
	View.bIssueXray = false;
	View.IssueXrayMode = 0;
	if (UMaterialParameterCollection* Mpc = X.Mpc.Get()) UKismetMaterialLibrary::SetVectorParameterValue(GetWorld(), Mpc, TEXT("Bubble"), FLinearColor(0.f, 0.f, 0.f, 0.f));
	if (AActor* A = X.BubbleActor.Get()) A->Destroy();
	X.BubbleActor.Reset();
	X.Anim = 0;
	if (X.bEyePending)
	{
		X.bEyePending = false;
		if (APlayerController* PC = PlayerController()) if (PC->PlayerCameraManager) PC->PlayerCameraManager->StopCameraFade();
	}
	if (UMaterialInstanceDynamic* M = X.Mid.Get()) M->SetScalarParameterValue(TEXT("Reveal"), 1.f);
	if (UMaterialInstanceDynamic* FM = X.FocusMid.Get()) FM->SetScalarParameterValue(TEXT("Bright"), 1.f);
	View.IssueXrayElements = -1;
	View.bIssueOrbited = false;
	for (TPair<TWeakObjectPtr<UMeshComponent>, TArray<TObjectPtr<UMaterialInterface>>>& E : X.FocusOrig)
	{
		if (UMeshComponent* C = E.Key.Get()) { for (int32 i = 0; i < E.Value.Num(); ++i) C->SetMaterial(i, E.Value[i]); C->SetTranslucentSortPriority(0); }
	}
	X.FocusOrig.Reset();
	for (const TWeakObjectPtr<UPrimitiveComponent>& P : X.Focus) if (UPrimitiveComponent* C = P.Get()) { C->SetRenderCustomDepth(false); C->SetCustomDepthStencilValue(0); }
	X.Focus.Reset();
	X.FocusGuid.Reset();
	for (const TWeakObjectPtr<AActor>& A : X.HiddenTiles) if (AActor* T = A.Get()) T->SetActorHiddenInGame(false);
	X.HiddenTiles.Reset();
	if (UCameraComponent* Cam = Feed(this).Cam.Get())
	{
		Cam->PostProcessSettings.WeightedBlendables.Array.RemoveAll([&X](const FWeightedBlendable& Wb)
			{ return Wb.Object == X.Outline.Get() || (X.InkMid.IsValid() && Wb.Object == X.InkMid.Get()); });
		if (X.ExposureState != 0)
		{
			FPostProcessSettings& PP = Cam->PostProcessSettings;
			PP.bOverride_AutoExposureSpeedUp = X.bOverUp; PP.AutoExposureSpeedUp = X.SpeedUp;
			PP.bOverride_AutoExposureSpeedDown = X.bOverDown; PP.AutoExposureSpeedDown = X.SpeedDown;
			X.ExposureState = 0;
		}
		X.bCutPending = false;
		X.bFadeUsed = false;
		View.IssueBlack = 0.f;
	}
	if (bImmediate)
	{
		// the mode closes: every clay component gets its own materials back now
		for (TPair<TWeakObjectPtr<UMeshComponent>, TArray<TObjectPtr<UMaterialInterface>>>& E : X.Clay)
		{
			if (UMeshComponent* C = E.Key.Get())
			{
				for (int32 i = 0; i < E.Value.Num(); ++i) C->SetMaterial(i, E.Value[i]);
				C->SetOverlayMaterial(nullptr);
				C->SetRenderCustomDepth(false);
				C->SetCustomDepthStencilValue(0);
			}
		}
		for (const TWeakObjectPtr<UStaticMeshComponent>& N : X.NaniteOff) if (UStaticMeshComponent* SMC = N.Get()) SMC->SetForceDisableNanite(false);
		X.NaniteOff.Reset();
		for (TPair<TWeakObjectPtr<UInstancedStaticMeshComponent>, TArray<TPair<int32, FTransform>>>& E : X.HiddenInst)
		{
			if (UInstancedStaticMeshComponent* Ism = E.Key.Get())
			{
				for (const TPair<int32, FTransform>& I : E.Value) Ism->UpdateInstanceTransform(I.Key, I.Value, true, false, true);
				Ism->MarkRenderStateDirty();
			}
		}
		X.HiddenInst.Reset();
		X.Clay.Reset();
		X.State.Reset();
		X.Wave.Reset();
		for (const TWeakObjectPtr<UMeshComponent>& P : X.Hidden) if (UMeshComponent* C = P.Get()) C->SetVisibility(true);
		X.Hidden.Reset();
	}
	else
	{
		// back to the list: the model comes back as a wave from the pin
		X.Wave.Reset();
		for (const TPair<TWeakObjectPtr<UMeshComponent>, TArray<TObjectPtr<UMaterialInterface>>>& E : X.Clay)
		{
			if (const UMeshComponent* C = E.Key.Get()) X.Wave.Emplace(FVector::Dist(C->Bounds.Origin, X.WaveFrom), E.Key);
		}
		for (const TWeakObjectPtr<UMeshComponent>& P : X.Hidden) if (const UMeshComponent* C = P.Get()) X.Wave.Emplace(FVector::Dist(C->Bounds.Origin, X.WaveFrom), P);
		for (const TPair<TWeakObjectPtr<UInstancedStaticMeshComponent>, TArray<TPair<int32, FTransform>>>& E : X.HiddenInst)
			if (UInstancedStaticMeshComponent* C = E.Key.Get()) X.Wave.Emplace(FVector::Dist(C->Bounds.Origin, X.WaveFrom), TWeakObjectPtr<UMeshComponent>(C));
		X.Wave.Sort([](const TPair<double, TWeakObjectPtr<UMeshComponent>>& A, const TPair<double, TWeakObjectPtr<UMeshComponent>>& B) { return A.Key > B.Key; });
	}
	if (bWasOn) UE_LOG(LogCelestialIssues, Display, TEXT("issues x-ray cleared (%s)"), bImmediate ? TEXT("at once") : TEXT("wave"));
}

void UCelestialToolsSubsystem::TickIssueBubbleAnim()
{
	using namespace CelestialIssues;
	FXray& X = Xray(this);
	UWorld* W = GetWorld();
	UMaterialParameterCollection* Mpc = X.Mpc.Get();
	UMaterialInstanceDynamic* Skin = X.BubbleMid.Get();
	UMaterialInstanceDynamic* Clay = X.Mid.Get();
	UMaterialInstanceDynamic* Focus = X.FocusMid.Get();
	const double Now = FApp::GetCurrentTime();
	auto SetR = [&](float R)
	{
		if (Mpc && W) UKismetMaterialLibrary::SetVectorParameterValue(W, Mpc, TEXT("Bubble"),
			FLinearColor(float(X.BubbleC.X), float(X.BubbleC.Y), float(X.BubbleC.Z), FMath::Max(0.01f, R)));
		if (AActor* A = X.BubbleActor.Get()) A->SetActorScale3D(FVector(FMath::Max(0.001f, R / 100.f)));
	};
	auto CancelEye = [&]()
	{
		if (!X.bEyePending) return;
		X.bEyePending = false;
		if (APlayerController* PC = PlayerController()) if (PC->PlayerCameraManager) PC->PlayerCameraManager->StopCameraFade();
	};
	if (X.Anim == 0)
	{
		if (View.IssueXrayMode >= 1 && Focus) Focus->SetScalarParameterValue(TEXT("Bright"), 1.f);
		return;
	}
	const float T = float(Now - X.AnimT0);
	if (X.Anim == 1)
	{
		// open: fade out 0.2 s, the eye moves, fade in 0.3 s, the sphere grows
		// 0.6 s (ease-out cubic, no overshoot); no wobble, no flash, no pulse
		if (X.bEyePending && T >= 0.2f)
		{
			X.bEyePending = false;
			FFeed& F = Feed(this);
			F.OrbYaw = X.EyeYaw;
			F.OrbPitch = X.EyePitch;
			F.OrbDist = X.EyeDist;
			F.OrbAnimDist0 = 0.f;
			if (UCameraComponent* Cam = F.Cam.Get())
			{
				const FRotator Rot(F.OrbPitch, F.OrbYaw, 0.f);
				Cam->SetWorldLocationAndRotation(F.OrbPivot - Rot.Vector() * double(F.OrbDist), Rot);
			}
			// a cut in the black: the exposure meets the standing view at once (the engine forces the target on a cut)
			CutSoon(this);
		}
		const float U = FMath::Clamp((T - 0.5f) / 0.6f, 0.f, 1.f);
		SetR(FMath::Lerp(X.AnimFromR, X.AnimToR, 1.f - FMath::Pow(1.f - U, 3.f)));
		if (Skin) { Skin->SetScalarParameterValue(TEXT("Wobble"), 0.f); Skin->SetScalarParameterValue(TEXT("Flash"), 0.f); }
		if (Clay) Clay->SetScalarParameterValue(TEXT("Reveal"), 1.f);
		if (Focus) Focus->SetScalarParameterValue(TEXT("Bright"), 1.f);
		if (U >= 1.f) { X.Anim = 0; SetR(X.AnimToR); }
		return;
	}
	if (X.Anim == 2)
	{
		// close, 0.35 s: the sphere shrinks (ease-in cubic); then realistic
		CancelEye();
		const float U = FMath::Clamp(T / 0.35f, 0.f, 1.f);
		SetR(X.AnimFromR * (1.f - U * U * U));
		if (U >= 1.f)
		{
			X.Anim = 0;
			View.IssueXrayMode = 0;
			View.bIssueXray = false;
			RetargetIssueXray();
			// then back to ACC's own view, through the same black as the opening (a test: leaving the x-ray left the camera
			// at the bubble's standing view, behind the wall the bubble had opened)
			FFeed& F = Feed(this);
			UCameraComponent* Cam = F.Cam.Get();
			if (F.bTaken && Cam && FVector::Dist(Cam->GetComponentLocation(), F.P1) > 30.0)
			{
				X.Anim = 5;
				X.AnimT0 = FApp::GetCurrentTime();
				X.bEyePending = true;
				X.bFadeUsed = true;
			}
		}
		return;
	}
	if (X.Anim == 5)
	{
		if (X.bEyePending && T >= 0.2f)
		{
			X.bEyePending = false;
			FFeed& F = Feed(this);
			if (UCameraComponent* Cam = F.Cam.Get())
			{
				Cam->SetWorldLocationAndRotation(F.P1, F.Q1);
				const FVector D = F.OrbPivot - F.P1;
				F.OrbDist = FMath::Clamp(float(D.Size()), 120.f, 12000.f);
				const FRotator R0 = D.Rotation();
				F.OrbYaw = float(R0.Yaw);
				F.OrbPitch = float(R0.Pitch);
			}
			F.bOrbit = false;
			F.OrbAnimDist0 = 0.f;
			F.OrbDriftUntil = 0.0;
			View.bIssueOrbited = false;
			CutSoon(this);
		}
		if (T >= 0.5f) { X.Anim = 0; X.bFadeUsed = false; }
		return;
	}
	if (X.Anim == 3)
	{
		// to the full x-ray: no burst - the full x-ray takes over, its paper and ink fading in (anim 4)
		CancelEye();
		View.IssueXrayMode = 2;
		View.bIssueXray = true;
		RetargetIssueXray();
		X.Anim = 4;
		X.AnimT0 = FApp::GetCurrentTime();
		return;
	}
	if (X.Anim == 4)
	{
		const float U = FMath::Clamp(T / 0.6f, 0.f, 1.f), E = U * U * (3.f - 2.f * U);
		if (UMaterialInstanceDynamic* Ink = X.InkMid.Get())
		{
			TArray<FString> V;
			CVarIssuesXrayPaper.GetValueOnGameThread().ParseIntoArrayWS(V);
			Ink->SetScalarParameterValue(TEXT("Paper"), (V.Num() > 0 ? FCString::Atof(*V[0]) : 0.95f) * E);
			Ink->SetScalarParameterValue(TEXT("Ink"), (V.Num() > 1 ? FCString::Atof(*V[1]) : 0.75f) * E);
		}
		if (U >= 1.f) { X.Anim = 0; X.PaperWritten.Reset(); }
	}
}
