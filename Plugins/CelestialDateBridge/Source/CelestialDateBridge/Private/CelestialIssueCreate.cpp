// A new ACC issue from the viewer, on the pad (phase D of the viewer's design spec,
// section 4). R2 in the Issues list shows a reticle; Cross on a model element places the pin: the hit point goes back to Revit internal
// feet through that file's origin (acc-issues.json), the element is found by the IFC id its Datasmith actor carries in the shipped
// element index (ProjectLibrary/acc-elements, phase C). The form follows ACC's field order; R2 creates the issue through Model
// Coordination on the file version the model set holds (the route proven 2026-11-11, issue #6), polls the job, finds the new issue
// by its pin, title and creator, and attaches the view at the moment of placing (HUD hidden) through the Issues attachments flow.
//
// Every write here is the signed-in user's own action (R2 CREATE). The client sends the bearer token to
// developer.api.autodesk.com only; the screenshot's signed upload URL gets no token. A 403 is shown as "YOUR ACC ROLE CANNOT CREATE
// ISSUES HERE" and never retried. Truthful placement: a pin is linked to an ACC element only when exactly one element of that file
// version carries the actor's IFC id; copies sharing it (Revit keeps a copied element's IfcGUID) get the pin at the point, unlinked.
#include "CelestialToolsSubsystem.h"
#include "CelestialAccClient.h"
#include "CelestialAutodeskAuth.h"
#include "CelestialDualSense.h"
#include "LECGCVar.h"

#include "Async/Async.h"
#include "Camera/PlayerCameraManager.h"
#include "Components/PrimitiveComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "HAL/PlatformTime.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "ImageUtils.h"
#include "InputActionValue.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UnrealClient.h"

#include <atomic>

DEFINE_LOG_CATEGORY_STATIC(LogCelestialIssueCreate, Log, All);

namespace CelestialExplore { FString MetaValue(const AActor* Actor, const TCHAR* Key); }                   // CelestialExplore.cpp
namespace CelestialProvenance { FString ModelOf(const UPrimitiveComponent* C, FString& OutDiscipline); }      // CelestialToolsSubsystem.cpp

LECG_CVAR(float, CVarIssueReach, TEXT("lecg.Issues.NewReach"), 6000.f, TEXT("New ACC issue: how far the reticle reaches, cm"));
LECG_CVAR(int32, CVarIssueScriptedCreate, TEXT("lecg.Issues.ScriptedCreate"), 0,
	TEXT("1: a scripted run (-LECGScript) may send a real ACC create. 0 (default): only a person's R2 creates; scripts stop at the dry run"));

namespace CelestialIssueCreate
{
	struct FTypeOption { FString TypeId, SubtypeId, Label; };
	struct FPerson { FString Id, Name; };
	struct FMsDoc { FString VersionUrn, ViewableName; int32 Version = 0; };

	// the in-memory screenshot's request name: the engine hands its pixels to the delegate (lecg.Record and lecg.Shot skip it)
	const TCHAR* const ShotMarker = TEXT("lecg_issue_shot_memory");

	struct FShot
	{
		std::atomic<bool> bReady{ false };
		TArray<uint8> Jpeg;
		int32 Width = 0, Height = 0;
	};

	struct FNew
	{
		TWeakObjectPtr<const UObject> Owner;
		uint32 Serial = 0;                 // this draft's number: answers carry it, an ended draft's answers are dropped
		bool bDry = false;                 // a test without a signed-in client: everything up to the body, nothing sent
		CelestialAcc::FConfig Config;      // dry: read from disk; live: the client's
		int32 ModelIdx = INDEX_NONE;
		TMap<FString, TSharedPtr<CelestialAcc::FElementIndex>> Indexes;     // lineage -> this file version's elements
		TArray<FString> ToLoad;
		TMap<FString, FMsDoc> MsDocs;      // lineage -> the version and view the model set holds
		int32 MsStatus = 0;                // 0 not asked, 1 asked, 200 read, 3 no good answer (MsHttp; asked again on place / create)
		int32 MsHttp = 0;                  // that answer's HTTP status (0 / -1: none came)
		// under the reticle
		bool bTargetOk = false;
		FString TargetFile, TargetLineage, TargetGuid;
		FVector TargetOrigin = FVector::ZeroVector, TargetHit = FVector::ZeroVector;
		TArray<CelestialAcc::FElementRef> TargetRefs;
		// the placed pin
		FString File, Lineage, ActorGuid;
		FVector PinCm = FVector::ZeroVector, PinFt = FVector::ZeroVector;
		int32 ObjectId = -1, RefCount = 0, IndexVersion = 0;
		FString ExternalId;
		bool bPlaced = false;
		bool bIndexed = false;             // this build has the pin's file's element list
		bool bFormDirty = false;           // an answer changed what the form shows: TickNewIssue rebuilds it
		// the form
		FString Title, Description, Location;
		TArray<FTypeOption> Types;
		int32 TypeIdx = 0;
		TArray<FString> Statuses;
		int32 StatusIdx = 0;
		TArray<FPerson> People;
		int32 PersonIdx = -1;              // -1: unassigned
		int32 DueDays = -1;                // -1: none; else days from today
		bool bAttachShot = true;
		TSharedPtr<FShot, ESPMode::ThreadSafe> Shot;
		FDelegateHandle ShotHandle;
		double ShotAskedAt = 0.0;          // the request went to the engine
		bool bShotWanted = false;          // asked for, waiting for another capture still pending (never overwritten)
		double ShotWantedAt = 0.0;
		bool bScreenMessagesWere = true;   // GAreScreenMessagesEnabled before our request: restored when it is withdrawn
		bool bThumbTried = false;          // this shot's thumbnail was made (or could not be): once per shot
		// sending
		int32 Step = 0;                    // 0 idle, 1 posted, 2 job, 3 finding, 4 attaching, 9 done
		FString JobId, IssueId, Error, AttachNote;
		int32 DisplayId = 0, Polls = 0;
		double NextAt = 0.0;
		double SendClock = 0.0;            // seconds of viewer time since the create was sent (the pause menu stops it)
		TSharedPtr<FCelestialAccClient::FTicket> CreateTicket;     // the POST: withdrawn when its deadline passes before it went out
		FDateTime SentUtc;
		bool bBusy = false;
		double DiscardAskedAt = 0.0;
		bool bCameraFree = false;
		// tests: the reticle's ray from one world point through another instead of the camera's (lecg.Issues new aim)
		bool bAimOverride = false;
		FVector AimFrom = FVector::ZeroVector, AimTo = FVector::ZeroVector;
	};

	/** The draft's screenshot goes: a capture it asked for that has not run is withdrawn (or the engine would write it to a file
	 *  once no delegate is bound), the delegate is unbound (or every later capture would come here), the pixels are dropped. */
	void DropShot(FNew& S)
	{
		if (S.ShotHandle.IsValid())
		{
			if (FScreenshotRequest::IsScreenshotRequested() && FScreenshotRequest::GetFilename().Contains(ShotMarker))
			{
				FScreenshotRequest::Reset();
				GAreScreenMessagesEnabled = S.bScreenMessagesWere;     // Reset skips the restore the engine does after a capture
			}
			UGameViewportClient::OnScreenshotCaptured().Remove(S.ShotHandle);
			S.ShotHandle.Reset();
		}
		S.Shot.Reset();
		S.bShotWanted = false;
		S.bThumbTried = false;
	}

	FNew& New(const UObject* Owner)
	{
		static FNew S;
		if (S.Owner.Get() != Owner)
		{
			DropShot(S);      // a capture still bound to the earlier owner's draft never outlives it
			S = FNew();
			S.Owner = Owner;
		}
		return S;
	}

	/** The draft an answer belongs to, or null when it ended meanwhile (a new draft never takes an old one's answers). */
	FNew* Draft(const UObject* Owner, uint32 Serial)
	{
		FNew& S = New(Owner);
		return Serial != 0 && S.Serial == Serial ? &S : nullptr;
	}

	uint32 NextSerial()
	{
		static uint32 N = 0;
		return ++N;
	}

	/** True while TickNewIssueInput runs a press of the person's (pad or keyboard): only then may a create write to ACC. */
	bool& FromPerson()
	{
		static bool b = false;
		return b;
	}

	// the element indexes: parsed once a process, on worker threads (1-2 MB of JSON each would cost frames on the game thread)
	struct FIndexCache
	{
		TMap<FString, TSharedPtr<CelestialAcc::FElementIndex>> Ready;     // a file that could not be read keeps a null entry
		TMap<FString, TFuture<TSharedPtr<CelestialAcc::FElementIndex>>> Pending;
	};

	FIndexCache& IndexCache()
	{
		static FIndexCache C;
		return C;
	}

	/** One file's index; null while it is read (bOutPending) or when it cannot be. */
	TSharedPtr<CelestialAcc::FElementIndex> IndexFor(const FString& File, bool& bOutPending)
	{
		bOutPending = false;
		if (File.IsEmpty()) return nullptr;
		FIndexCache& C = IndexCache();
		if (const TSharedPtr<CelestialAcc::FElementIndex>* R = C.Ready.Find(File)) return *R;
		if (TFuture<TSharedPtr<CelestialAcc::FElementIndex>>* P = C.Pending.Find(File))
		{
			if (!P->IsReady()) { bOutPending = true; return nullptr; }
			const TSharedPtr<CelestialAcc::FElementIndex> Out = P->Get();
			C.Pending.Remove(File);
			C.Ready.Add(File, Out);
			return Out;
		}
		C.Pending.Add(File, Async(EAsyncExecution::ThreadPool, [File]() -> TSharedPtr<CelestialAcc::FElementIndex>
		{
			FString Json, Err;
			const TSharedPtr<CelestialAcc::FElementIndex> I = MakeShared<CelestialAcc::FElementIndex>();
			if (FFileHelper::LoadFileToString(Json, *File) && I->Parse(Json, Err)) return I;
			return TSharedPtr<CelestialAcc::FElementIndex>();
		}));
		bOutPending = true;
		return nullptr;
	}

	TSharedPtr<FJsonObject> ParseJson(const FString& Text)
	{
		TSharedPtr<FJsonObject> O;
		if (Text.IsEmpty() || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), O)) return nullptr;
		return O;
	}

	FString StrField(const TSharedPtr<FJsonObject>& O, const TCHAR* Key)
	{
		FString S;
		return O.IsValid() && O->TryGetStringField(Key, S) ? S : FString();
	}

	const TArray<TSharedPtr<FJsonValue>>& ArrField(const TSharedPtr<FJsonObject>& O, const TCHAR* Key)
	{
		static const TArray<TSharedPtr<FJsonValue>> Empty;
		const TArray<TSharedPtr<FJsonValue>>* A = nullptr;
		return O.IsValid() && O->TryGetArrayField(Key, A) && A ? *A : Empty;
	}
	// the array lives inside the object. A temporary object (ArrField(ParseJson(...), ...) in a range-for) is freed
	// before the loop body runs: the 2026-11-13 crash on the first live model-set answer. Hold the parsed object in a local
	const TArray<TSharedPtr<FJsonValue>>& ArrField(TSharedPtr<FJsonObject>&& O, const TCHAR* Key) = delete;

	TArray<uint8> Utf8(const FString& S)
	{
		FTCHARToUTF8 U(*S);
		return TArray<uint8>(reinterpret_cast<const uint8*>(U.Get()), U.Length());
	}

	FString ShortFile(const FString& File)
	{
		FString F = File;
		F.RemoveFromEnd(TEXT(".rvt"));
		return F;
	}

	/** The level's file whose name holds this discipline word ("STRUC" -> "<PROJECT> - STRUC - Clean.rvt", "EL" -> <PREFIX>_EL_...). */
	const CelestialAcc::FPlaceFile* FileByWord(const CelestialAcc::FPlaceModel& Model, const FString& Word)
	{
		for (const CelestialAcc::FPlaceFile& F : Model.Files)
		{
			TArray<FString> FW;
			F.File.ToUpper().ParseIntoArray(FW, TEXT(" "));
			TArray<FString> Parts;
			for (const FString& X : FW) { TArray<FString> Y; X.ParseIntoArray(Y, TEXT("_")); Parts.Append(Y); }
			if (Parts.Contains(Word)) return &F;
		}
		return nullptr;
	}

	/** The file of the level's model an actor came from: its mesh's import folder's discipline (CelestialProvenance::ModelOf). */
	const CelestialAcc::FPlaceFile* FileByDiscipline(const CelestialAcc::FPlaceModel& Model, const UPrimitiveComponent* C)
	{
		FString Discipline;
		const FString Source = CelestialProvenance::ModelOf(C, Discipline);
		if (Source.IsEmpty()) return nullptr;
		TArray<FString> Words;
		Source.ToUpper().ParseIntoArray(Words, TEXT("_"));
		static const TCHAR* Disc[] = { TEXT("ARCH"), TEXT("STRUC"), TEXT("STR"), TEXT("MECH"), TEXT("ELEC"), TEXT("EL"), TEXT("PLUM"), TEXT("PLO"),
			TEXT("LIGHT"), TEXT("CIVIL"), TEXT("CCTV"), TEXT("FP") };
		for (const FString& W : Words)
		{
			bool bDisc = false;
			for (const TCHAR* D : Disc) bDisc |= W == D;
			if (!bDisc) continue;
			for (const CelestialAcc::FPlaceFile& F : Model.Files)
			{
				TArray<FString> FW;
				F.File.ToUpper().ParseIntoArray(FW, TEXT(" "));
				TArray<FString> Parts;
				for (const FString& X : FW) { TArray<FString> Y; X.ParseIntoArray(Y, TEXT("_")); Parts.Append(Y); }
				if (Parts.Contains(W)) return &F;
			}
		}
		return nullptr;
	}

	UTexture2D* TextureFromJpeg(const TArray<uint8>& Bytes)
	{
		IImageWrapperModule& Module = FModuleManager::LoadModuleChecked<IImageWrapperModule>(TEXT("ImageWrapper"));
		const TSharedPtr<IImageWrapper> W = Module.CreateImageWrapper(EImageFormat::JPEG);
		TArray<uint8> Raw;
		if (!W.IsValid() || !W->SetCompressed(Bytes.GetData(), Bytes.Num()) || !W->GetRaw(ERGBFormat::BGRA, 8, Raw)) return nullptr;
		UTexture2D* Tex = UTexture2D::CreateTransient(W->GetWidth(), W->GetHeight(), PF_B8G8R8A8);
		if (!Tex) return nullptr;
		Tex->SRGB = true;
		void* Dest = Tex->GetPlatformData()->Mips[0].BulkData.Lock(LOCK_READ_WRITE);
		FMemory::Memcpy(Dest, Raw.GetData(), Raw.Num());
		Tex->GetPlatformData()->Mips[0].BulkData.Unlock();
		Tex->UpdateResource();
		return Tex;
	}

	FString DueLabel(int32 Days)
	{
		if (Days < 0) return FString();
		const FDateTime D = FDateTime::Now() + FTimespan::FromDays(Days);
		static const TCHAR* M[] = { TEXT("Jan"), TEXT("Feb"), TEXT("Mar"), TEXT("Apr"), TEXT("May"), TEXT("Jun"), TEXT("Jul"), TEXT("Aug"), TEXT("Sep"), TEXT("Oct"), TEXT("Nov"), TEXT("Dec") };
		const FString Day = FString::Printf(TEXT("%d %s %d"), D.GetDay(), M[D.GetMonth() - 1], D.GetYear());
		return Days == 0 ? TEXT("Today  ·  ") + Day : Days == 1 ? TEXT("Tomorrow  ·  ") + Day : Day;
	}

	FString DueIso(int32 Days)
	{
		// ACC due dates are calendar dates (GET issues answers "2026-11-20"); the local day the user picked
		if (Days < 0) return FString();
		const FDateTime D = FDateTime::Now() + FTimespan::FromDays(Days);
		return FString::Printf(TEXT("%04d-%02d-%02d"), D.GetYear(), D.GetMonth(), D.GetDay());
	}

	FString StatusLabel(const FString& S)
	{
		FString L = S.Replace(TEXT("_"), TEXT(" "));
		if (!L.IsEmpty()) L[0] = FChar::ToUpper(L[0]);
		return L;
	}

	/** The file version the model set holds (its latest), or the index's own while the model set is not read (the dry test's
	 *  rule). The pin links its element only when the two are equal: dbIds change between versions. */
	int32 MsVersionOf(const FNew& S, const FString& Lineage, int32 IndexVersion)
	{
		const FMsDoc* Doc = S.MsDocs.Find(Lineage);
		return Doc ? Doc->Version : IndexVersion;
	}

	/** The form rows in ACC's field order (its issue panel: Title, Type, Status, Assigned to, Due date, Description, Location). */
	void BuildForm(FCelestialToolsView& V, const FNew& S)
	{
		using FRowT = FCelestialToolsView::FIssueFormRow;
		TArray<FRowT> Rows;
		auto Add = [&](const TCHAR* Label, const FString& Value, bool bRequired, bool bText, bool bPicker, bool bAction, bool bInfo)
		{
			FRowT R;
			R.Label = Label;
			R.Value = Value;
			R.bRequired = bRequired;
			R.bMissing = bRequired && Value.IsEmpty();
			R.bText = bText;
			R.bPicker = bPicker;
			R.bAction = bAction;
			R.bInfo = bInfo;
			Rows.Add(R);
		};
		Add(TEXT("Title"), S.Title, true, true, false, false, false);
		Add(TEXT("Type"), S.Types.IsValidIndex(S.TypeIdx) ? S.Types[S.TypeIdx].Label : FString(), true, false, true, false, false);
		Add(TEXT("Status"), S.Statuses.IsValidIndex(S.StatusIdx) ? StatusLabel(S.Statuses[S.StatusIdx]) : FString(TEXT("Open")), false, false, true, false, false);
		Add(TEXT("Assigned to"), S.People.IsValidIndex(S.PersonIdx) ? S.People[S.PersonIdx].Name : FString(TEXT("Unassigned")), false, false, true, false, false);
		Add(TEXT("Due date"), S.DueDays < 0 ? FString(TEXT("None")) : DueLabel(S.DueDays), false, false, true, false, false);
		Add(TEXT("Description"), S.Description, false, true, false, false, false);
		Add(TEXT("Location"), S.Location, false, true, false, false, false);
		FString Pin = ShortFile(S.File);
		if (S.IndexVersion > 0) Pin += FString::Printf(TEXT("  ·  V%d"), S.IndexVersion);
		const int32 MsVersion = MsVersionOf(S, S.Lineage, S.IndexVersion);
		if (S.ObjectId >= 0 && MsVersion == S.IndexVersion) Pin += TEXT("  ·  linked to its ACC element");
		else if (S.ObjectId >= 0) Pin += FString::Printf(TEXT("  ·  at the point (the model set holds V%d, this build's element list V%d)"), MsVersion, S.IndexVersion);
		else if (S.RefCount > 1) Pin += FString::Printf(TEXT("  ·  at the point (%d ACC elements share this IFC id)"), S.RefCount);
		else if (!S.bIndexed) Pin += TEXT("  ·  at the point (no ACC element list for this file in this build)");
		else Pin += TEXT("  ·  at the point (element not in the ACC version)");
		Add(TEXT("Placement"), Pin, false, false, false, false, true);
		const bool bShot = S.Shot.IsValid() && S.Shot->bReady && S.Shot->Jpeg.Num() > 0;
		Add(TEXT("Screenshot"), !S.bAttachShot ? FString(TEXT("Not attached")) : bShot ? FString(TEXT("Attached  ·  the view when the pin was placed")) : FString(TEXT("Taking it...")),
			false, false, true, false, false);
		Add(TEXT("CREATE IN ACC"), FString(), false, false, false, true, false);
		V.IssueForm = MoveTemp(Rows);
		V.IssueFormSel = FMath::Clamp(V.IssueFormSel, 0, V.IssueForm.Num() - 1);
	}

	/** The pickers' options from the client's reference data: active types and subtypes, the statuses a new issue may take here,
	 *  the project's people. Kept when already filled (the form is rebuilt as the reference arrives). */
	void FillOptions(FNew& S, const FCelestialAccClient* Acc)
	{
		if (!Acc) return;
		if (S.Types.Num() == 0)
		{
			const TSharedPtr<FJsonObject> Me = Acc->GetMe();
			bool bAll = true;
			if (Me.IsValid()) Me->TryGetBoolField(TEXT("allTypes"), bAll);
			TSet<FString> Permitted;
			if (Me.IsValid() && !bAll)
			{
				const TSharedPtr<FJsonObject>* Issues = nullptr;
				const TSharedPtr<FJsonObject>* NewObj = nullptr;
				if (Me->TryGetObjectField(TEXT("issues"), Issues) && Issues && (*Issues)->TryGetObjectField(TEXT("new"), NewObj) && NewObj)
				{
					for (const TSharedPtr<FJsonValue>& V : ArrField(*NewObj, TEXT("permittedTypes"))) if (V.IsValid()) Permitted.Add(V->AsString());
				}
			}
			for (const TSharedPtr<FJsonObject>& T : Acc->GetState().IssueTypes)
			{
				bool bActive = true;
				T->TryGetBoolField(TEXT("isActive"), bActive);
				if (!bActive) continue;
				const FString TypeId = StrField(T, TEXT("id")), TypeTitle = StrField(T, TEXT("title"));
				if (!bAll && Permitted.Num() && !Permitted.Contains(TypeId)) continue;
				for (const TSharedPtr<FJsonValue>& SV : ArrField(T, TEXT("subtypes")))
				{
					const TSharedPtr<FJsonObject> St = SV.IsValid() ? SV->AsObject() : nullptr;
					bool bStActive = true;
					if (St.IsValid()) St->TryGetBoolField(TEXT("isActive"), bStActive);
					if (!St.IsValid() || !bStActive) continue;
					FTypeOption O;
					O.TypeId = TypeId;
					O.SubtypeId = StrField(St, TEXT("id"));
					const FString StTitle = StrField(St, TEXT("title"));
					O.Label = StTitle.IsEmpty() || StTitle == TypeTitle ? TypeTitle : TypeTitle + TEXT("  ›  ") + StTitle;     // ACC's "Coordination > Clash"
					S.Types.Add(O);
				}
			}
		}
		if (S.Statuses.Num() == 0)
		{
			const TSharedPtr<FJsonObject> Me = Acc->GetMe();
			const TSharedPtr<FJsonObject>* Issues = nullptr;
			const TSharedPtr<FJsonObject>* NewObj = nullptr;
			if (Me.IsValid() && Me->TryGetObjectField(TEXT("issues"), Issues) && Issues && (*Issues)->TryGetObjectField(TEXT("new"), NewObj) && NewObj)
			{
				for (const TSharedPtr<FJsonValue>& V : ArrField(*NewObj, TEXT("permittedStatuses"))) if (V.IsValid()) S.Statuses.Add(V->AsString());
			}
			if (S.Statuses.Num() == 0) S.Statuses = { TEXT("open") };
			S.StatusIdx = FMath::Max(0, S.Statuses.IndexOfByKey(FString(TEXT("open"))));
		}
		if (S.People.Num() == 0)
		{
			for (const TSharedPtr<FJsonObject>& U : Acc->GetState().Users)
			{
				FPerson P;
				P.Id = StrField(U, TEXT("autodeskId"));
				P.Name = StrField(U, TEXT("name"));
				const FString Status = StrField(U, TEXT("status"));
				if (P.Id.IsEmpty() || P.Name.IsEmpty() || (!Status.IsEmpty() && Status != TEXT("active"))) continue;
				S.People.Add(P);
			}
			S.People.Sort([](const FPerson& A, const FPerson& B) { return A.Name < B.Name; });
		}
	}

	/** Asks the engine now when no other capture is pending (a lecg.Shot or lecg.Record frame is never overwritten); true = asked.
	 *  The view as it is, without the HUD (bShowUI false): the pixels come to the delegate, never to a file. */
	bool TryShot(FNew& S)
	{
		if (!S.bShotWanted || FScreenshotRequest::IsScreenshotRequested()) return false;
		S.bShotWanted = false;
		S.Shot = MakeShared<FShot, ESPMode::ThreadSafe>();
		TSharedPtr<FShot, ESPMode::ThreadSafe> Shot = S.Shot;
		S.ShotHandle = UGameViewportClient::OnScreenshotCaptured().AddLambda([Shot](int32 W, int32 H, const TArray<FColor>& Colors)
		{
			if (!Shot.IsValid() || Shot->bReady || Shot->Width > 0 || !FScreenshotRequest::GetFilename().Contains(ShotMarker)) return;
			Shot->Width = W;
			Shot->Height = H;
			TSharedRef<TArray<FColor>> Copy = MakeShared<TArray<FColor>>(Colors);
			AsyncTask(ENamedThreads::AnyBackgroundThreadNormalTask, [Shot, Copy, W, H]()
			{
				TArray64<uint8> Bytes;
				// opaque alpha: the backbuffer's alpha is not the picture
				for (FColor& C : *Copy) C.A = 255;
				if (FImageUtils::CompressImage(Bytes, TEXT("jpg"), FImageView(Copy->GetData(), W, H), 85)) Shot->Jpeg = TArray<uint8>(Bytes.GetData(), int32(Bytes.Num()));
				Shot->bReady = true;
			});
		});
		S.bScreenMessagesWere = GAreScreenMessagesEnabled;
		FScreenshotRequest::RequestScreenshot(ShotMarker, false, false);
		S.ShotAskedAt = FPlatformTime::Seconds();
		return true;
	}

	/** A new screenshot for the draft: the earlier one (another pin's view) goes first. */
	void AskScreenshot(FNew& S)
	{
		DropShot(S);
		S.bShotWanted = true;
		S.ShotWantedAt = FPlatformTime::Seconds();
		TryShot(S);
	}

	/** The model set's current version: the file version and the view a Model Coordination pin is made on. Asked at R2, and again
	 *  on place / create after an answer that did not come or was not 200 (a network blip must not leave the draft stuck). */
	void AskModelSet(UCelestialToolsSubsystem* Tools, FNew& S, FCelestialAccClient* Acc)
	{
		if (!Tools || !Acc || !S.Config.Models.IsValidIndex(S.ModelIdx) || S.MsStatus == 1 || S.MsStatus == 200) return;
		const CelestialAcc::FPlaceModel& Model = S.Config.Models[S.ModelIdx];
		S.MsStatus = 1;
		TWeakObjectPtr<UCelestialToolsSubsystem> Self(Tools);
		FCelestialAccClient::FRequest R;
		R.Url = FString::Printf(TEXT("https://developer.api.autodesk.com/bim360/modelset/v3/containers/%s/modelsets/%s/versions/latest"),
			*CelestialAutodeskAuth::UrlEncode(S.Config.ProjectId), *CelestialAutodeskAuth::UrlEncode(Model.ModelSetId));
		R.Done = [Self, Serial = S.Serial](const FCelestialAccClient::FResponse& Resp)
		{
			if (!Self.IsValid()) return;
			FNew* NP = Draft(Self.Get(), Serial);
			if (!NP) return;      // that draft ended: its late answer must not land in the next one
			FNew& N = *NP;
			N.MsHttp = Resp.Status;
			N.MsStatus = Resp.Status == 200 ? 200 : 3;
			const TSharedPtr<FJsonObject> J = ParseJson(Resp.Text);      // held: the array below lives inside it
			for (const TSharedPtr<FJsonValue>& DV : ArrField(J, TEXT("documentVersions")))
			{
				const TSharedPtr<FJsonObject> D = DV.IsValid() ? DV->AsObject() : nullptr;
				FString Lineage = StrField(D, TEXT("documentLineage"));
				if (Lineage.IsEmpty()) { const TSharedPtr<FJsonObject>* L = nullptr; if (D.IsValid() && D->TryGetObjectField(TEXT("documentLineage"), L) && L) Lineage = StrField(*L, TEXT("lineageUrn")); }
				FMsDoc Doc;
				Doc.VersionUrn = StrField(D, TEXT("versionUrn"));
				Doc.ViewableName = StrField(D, TEXT("viewableName"));
				int32 Q = INDEX_NONE;
				if (Doc.VersionUrn.FindLastChar(TEXT('='), Q)) Doc.Version = FCString::Atoi(*Doc.VersionUrn.Mid(Q + 1));
				if (!Lineage.IsEmpty() && !Doc.VersionUrn.IsEmpty()) N.MsDocs.Add(Lineage, Doc);
			}
			N.bFormDirty = true;     // the placement line follows the version the model set holds (TickNewIssue rebuilds the form)
			UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: model set latest version HTTP %d, %d files"), Resp.Status, N.MsDocs.Num());
		};
		Acc->Send(MoveTemp(R), true);
	}
}


// an alias, not a using-directive: unity builds merge this file with others (StatusLabel is CelestialIssues' too)
namespace IC = CelestialIssueCreate;

// --- begin / end -------------------------------------------------------------------------------------------------------------------

void UCelestialToolsSubsystem::BeginNewIssue()
{
	if (View.IssueNewStage != 0) return;
	FCelestialAccClient* Acc = AccClient();
	IC::FNew& S = IC::New(this);
	const bool bDry = S.bDry;          // set by the test hook just before
	S = IC::FNew();
	S.Owner = this;
	S.Serial = IC::NextSerial();
	S.bDry = bDry;
	if (!Acc && !bDry)
	{
		ShowToast(TEXT("Sign in with Autodesk to create issues"));
		PlayUI(TEXT("UI_Negative"));
		return;
	}
	if (Acc) S.Config = Acc->GetConfig();
	else
	{
		FString Json, Err;
		if (!FFileHelper::LoadFileToString(Json, *FPaths::Combine(CelestialAcc::DataDir(BuildRootDir()), TEXT("acc-issues.json"))) || !S.Config.Parse(Json, Err))
		{
			ShowToast(TEXT("ACC is not set up in this build"));
			PlayUI(TEXT("UI_Negative"));
			return;
		}
	}
	UWorld* W = GetWorld();
	const FString Level = W ? FPaths::GetBaseFilename(UWorld::RemovePIEPrefix(W->GetOutermost()->GetName())) : FString();
	const CelestialAcc::FPlaceModel* Model = S.Config.ModelForLevel(Level);
	if (!Model)
	{
		ShowToast(TEXT("This model is not linked to an ACC project"));
		PlayUI(TEXT("UI_Negative"));
		return;
	}
	if (Model->ModelSetId.IsEmpty())
	{
		ShowToast(TEXT("This model is in no Model Coordination model set yet: ACC cannot pin issues on it"));
		PlayUI(TEXT("UI_Negative"));
		return;
	}
	// what this user may do with issues here (Issues users/me, read by the client's reference sync)
	const TSharedPtr<FJsonObject> Me = Acc ? Acc->GetMe() : nullptr;
	if (Me.IsValid())
	{
		bool bCreate = false;
		for (const TSharedPtr<FJsonValue>& V : IC::ArrField(Me, TEXT("permissionLevels"))) bCreate |= V.IsValid() && V->AsString() == TEXT("create");
		if (!bCreate)
		{
			ShowToast(TEXT("YOUR ACC ROLE CANNOT CREATE ISSUES HERE"));
			PlayUI(TEXT("UI_Negative"));
			return;
		}
	}
	S.ModelIdx = UE_PTRDIFF_TO_INT32(Model - S.Config.Models.GetData());
	for (const CelestialAcc::FPlaceFile& F : Model->Files) S.ToLoad.Add(F.LineageUrn);
	IC::AskModelSet(this, S, Acc);
	View.IssueNewStage = 1;
	View.IssueNewTarget.Reset();
	View.IssueNewTargetSub.Reset();
	View.IssueNewTargetKind = 0;
	View.IssueNewNote.Reset();
	View.IssueNewShot.Reset();
	View.bIssueNewShotLarge = false;
	// aiming moves the camera: the sticks walk and look again (the list keeps the player still)
	if (APlayerController* PC = PlayerController()) { PC->ResetIgnoreMoveInput(); PC->ResetIgnoreLookInput(); S.bCameraFree = true; }
	PlayUI(TEXT("UI_Open"));
	UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: aiming on %s (%s, model set %s, %d files)%s"), *Level, *Model->Key, *Model->ModelSetId, Model->Files.Num(),
		bDry ? TEXT(", dry test (nothing is sent)") : TEXT(""));
}

void UCelestialToolsSubsystem::EndNewIssue()
{
	IC::FNew& S = IC::New(this);
	IC::DropShot(S);
	if (UTexture2D* Old = View.IssueNewShot.Get()) HomeTextures.Remove(Old);
	if (S.bCameraFree)
	{
		if (APlayerController* PC = PlayerController()) { PC->SetIgnoreMoveInput(true); PC->SetIgnoreLookInput(true); }
		S.bCameraFree = false;
	}
	if (View.TextEntry.bOpen && View.TextEntry.bFreeText) CloseTextEntry(false);
	S = IC::FNew();
	S.Owner = this;
	View.IssueNewStage = 0;
	View.IssueForm.Reset();
	View.IssueNewNote.Reset();
	View.IssueNewShot.Reset();
	View.bIssueNewShotLarge = false;
}

// --- the form --------------------------------------------------------------------------------------------------------------------------



// --- every frame -----------------------------------------------------------------------------------------------------------------------

void UCelestialToolsSubsystem::TickNewIssue(APlayerController* PC, float DeltaTime)
{
	IC::FNew& S = IC::New(this);
	if (View.IssueNewStage == 0) return;
	FCelestialAccClient* Acc = AccClient();
	if (!Acc && !S.bDry)
	{
		// signed out meanwhile: nothing of the draft stays (once sent, ACC may still have made it)
		const bool bSent = View.IssueNewStage >= 3;
		EndNewIssue();
		ShowToast(bSent ? FString(TEXT("Signed out while ACC was creating the issue: check it in ACC")) : FString(TEXT("Signed out: the new issue was dropped")));
		return;
	}
	// the element indexes of the level's files: parsed once a process on worker threads (IC::IndexFor), taken as they are ready
	for (int32 i = S.ToLoad.Num() - 1; i >= 0; --i)
	{
		const FString Lineage = S.ToLoad[i];
		const FString File = CelestialAcc::ElementIndexFile(CelestialAcc::DataDir(BuildRootDir()), Lineage);
		bool bPending = false;
		const TSharedPtr<CelestialAcc::FElementIndex> Index = IC::IndexFor(File, bPending);
		if (bPending) continue;
		S.ToLoad.RemoveAt(i);
		if (Index.IsValid()) S.Indexes.Add(Lineage, Index);
		else UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: no element index for %s (%s)"), *Lineage, File.IsEmpty() ? TEXT("none shipped") : TEXT("unreadable"));
	}
	// the screenshot waits for another capture still pending (3 s at most), then goes to the engine
	if (S.bShotWanted && !IC::TryShot(S) && FPlatformTime::Seconds() - S.ShotWantedAt > 3.0)
	{
		S.bShotWanted = false;
		if (View.IssueNewStage == 2) { S.bAttachShot = false; IC::BuildForm(View, S); }     // the form says so; a send says it at the end
		UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: no screenshot (another capture held the screen)"));
	}
	// the JPEG is ready (a background task compressed it) -> the form's thumbnail; a failed compression is no screenshot
	if (S.Shot.IsValid() && S.Shot->bReady && !S.bThumbTried)
	{
		S.bThumbTried = true;
		if (S.Shot->Jpeg.Num() == 0)
		{
			IC::DropShot(S);
			if (View.IssueNewStage == 2) S.bAttachShot = false;
			UE_LOG(LogCelestialIssueCreate, Warning, TEXT("new issue: the screenshot could not be compressed"));
		}
		else if (UTexture2D* Tex = IC::TextureFromJpeg(S.Shot->Jpeg)) { HomeTextures.Add(Tex); View.IssueNewShot = Tex; }
		if (View.IssueNewStage == 2) IC::BuildForm(View, S);
	}
	// unbound as soon as the pixels came (not after the JPEG): while bound, every other capture would come here instead of to a file
	if (S.ShotHandle.IsValid() && S.Shot.IsValid() && S.Shot->Width > 0) { UGameViewportClient::OnScreenshotCaptured().Remove(S.ShotHandle); S.ShotHandle.Reset(); }
	if (S.bFormDirty) { S.bFormDirty = false; if (View.IssueNewStage == 2) IC::BuildForm(View, S); }
	// the client's reference data may arrive after the pin was placed (a sign-in just now): the pickers fill in then
	if (View.IssueNewStage == 2 && Acc && (S.Types.Num() == 0 || S.People.Num() == 0) && (Acc->GetState().IssueTypes.Num() > 0 || Acc->GetState().Users.Num() > 0))
	{
		const int32 HadTypes = S.Types.Num(), HadPeople = S.People.Num();
		IC::FillOptions(S, Acc);
		if (S.Types.Num() != HadTypes || S.People.Num() != HadPeople) IC::BuildForm(View, S);
	}
	if (S.ShotHandle.IsValid() && FPlatformTime::Seconds() - S.ShotAskedAt > 3.0)
	{
		// never answered (a capture is blocked, or another one ran): no screenshot this time (DropShot withdraws the request)
		IC::DropShot(S);
		if (View.IssueNewStage == 2) { S.bAttachShot = false; IC::BuildForm(View, S); }     // a send says it at the end instead
	}

	if (View.IssueNewStage == 1)
	{
		// the reticle: what the screen centre is on, and whether a pin can go there
		UWorld* W = GetWorld();
		APlayerCameraManager* PCM = PC ? PC->PlayerCameraManager.Get() : nullptr;
		S.bTargetOk = false;
		View.IssueNewTargetKind = 0;
		View.IssueNewTarget.Reset();
		View.IssueNewTargetSub.Reset();
		if (!W || !PCM || !S.Config.Models.IsValidIndex(S.ModelIdx)) return;
		const CelestialAcc::FPlaceModel& Model = S.Config.Models[S.ModelIdx];
		const FVector Eye = S.bAimOverride ? S.AimFrom : PCM->GetCameraLocation();
		const FVector Fwd = S.bAimOverride ? (S.AimTo - S.AimFrom).GetSafeNormal() : PCM->GetCameraRotation().Vector();
		FCollisionQueryParams Q(SCENE_QUERY_STAT(CelestialNewIssue), true, PC->GetPawn());
		FHitResult Hit;
		if (!W->LineTraceSingleByChannel(Hit, Eye, Eye + Fwd * CVarIssueReach.GetValueOnGameThread(), ECC_Visibility, Q) || !Hit.GetActor())
		{
			View.IssueNewTarget = TEXT("Aim at a model element");
			return;
		}
		const AActor* Actor = Hit.GetActor();
		const FString Guid = CelestialExplore::MetaValue(Actor, TEXT("Element*IfcGUID"));
		{
			// what the reticle is on, once per new target (tests and support: no secret in it)
			static TWeakObjectPtr<const UPrimitiveComponent> LastLogged;
			if (LastLogged.Get() != Hit.GetComponent())
			{
				LastLogged = Hit.GetComponent();
				FString Discipline;
				const FString Source = CelestialProvenance::ModelOf(Hit.GetComponent(), Discipline);
				const UStaticMeshComponent* SMC = Cast<UStaticMeshComponent>(Hit.GetComponent());
				TArray<FString> Tags;
				for (const FName& T : Actor->Tags) Tags.Add(T.ToString());
				UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: reticle on %s (%s) [%s] %s mesh %s, source '%s', IFC '%s' at %s"), *Actor->GetName(), *Actor->GetClass()->GetName(),
					*FString::Join(Tags, TEXT(",")), *GetNameSafe(Hit.GetComponent()), SMC && SMC->GetStaticMesh() ? *SMC->GetStaticMesh()->GetPathName() : TEXT("-"), *Source, *Guid,
					*Hit.ImpactPoint.ToCompactString());
			}
		}
		const FString Cat = CelestialExplore::MetaValue(Actor, TEXT("Element*Category"));
		FString Type = CelestialExplore::MetaValue(Actor, TEXT("Element*Type"));
		if (Type.IsEmpty()) Type = CelestialExplore::MetaValue(Actor, TEXT("Element*Family"));
		// the file first: the actor's own Datasmith scene decides the coordinate origin (the pilot project's files differ by metres), so it comes
		// from the actor - its MEP import tag (LECG_MEP=<discipline>), else its mesh's import folder - never from an id that another
		// file may share (a UniqueId survives Save As, a stored IfcGUID survives copy-paste). Then the element, in that file's index
		// only: the Revit UniqueId tag ("Revit.Element.UniqueId.<uid>") names it exactly; without it, the IFC id (copies share it)
		FString Uid, MepDiscipline;
		static const FString UidTag = TEXT("Revit.Element.UniqueId."), MepTag = TEXT("LECG_MEP=");
		for (const FName& T : Actor->Tags)
		{
			const FString TS = T.ToString();
			if (TS.StartsWith(UidTag, ESearchCase::CaseSensitive)) Uid = TS.Mid(UidTag.Len());
			else if (TS.StartsWith(MepTag, ESearchCase::CaseSensitive)) MepDiscipline = TS.Mid(MepTag.Len());
		}
		auto Look = [&](const CelestialAcc::FPlaceFile& F, TArray<CelestialAcc::FElementRef>& Out) -> bool
		{
			const TSharedPtr<CelestialAcc::FElementIndex>* I = S.Indexes.Find(F.LineageUrn);
			if (!I || !I->IsValid()) return false;
			if (!Uid.IsEmpty())
			{
				// the UniqueId names the element exactly: missing from this index = not in that ACC version. Its IFC id would find a
				// copy or the source it was copied from: another element
				const CelestialAcc::FElementRef* R = (*I)->ByExternalId.Find(Uid);
				if (R) Out = { *R };
				return R != nullptr;
			}
			const TArray<CelestialAcc::FElementRef>* G = Guid.IsEmpty() ? nullptr : (*I)->ByActorGuid.Find(Guid);
			if (G) Out = *G;
			return G != nullptr;
		};
		View.IssueNewTarget = !Cat.IsEmpty() ? (Type.IsEmpty() ? Cat : Cat + TEXT("  ·  ") + Type) : FString(TEXT("Not a model element"));
		const CelestialAcc::FPlaceFile* File = !MepDiscipline.IsEmpty() ? IC::FileByWord(Model, MepDiscipline.ToUpper()) : IC::FileByDiscipline(Model, Hit.GetComponent());
		// an element list still being read (the first moment after R2): the pin waits for it, or it would go unlinked (or, with no
		// file from the import, an id two files share would land on the only list read so far: the pilot project's origins differ by metres)
		if (File ? S.ToLoad.Contains(File->LineageUrn) : S.ToLoad.Num() > 0)
		{
			View.IssueNewTargetSub = File ? IC::ShortFile(File->File) + TEXT("  ·  reading its ACC elements...") : FString(TEXT("Reading this model's ACC elements..."));
			return;
		}
		TArray<CelestialAcc::FElementRef> Found;
		if (File) Look(*File, Found);      // its element in its own file, or none: then the pin goes at the point
		else
		{
			// no file from the import: only an element that exactly one of the level's files holds decides it
			int32 Holders = 0;
			for (const CelestialAcc::FPlaceFile& F : Model.Files)
			{
				TArray<CelestialAcc::FElementRef> Out;
				if (Look(F, Out)) { ++Holders; File = &F; Found = MoveTemp(Out); }
			}
			if (Holders != 1) { File = nullptr; Found.Reset(); }
		}
		if (!File)
		{
			View.IssueNewTargetSub = TEXT("Not from this project's ACC files");
			return;
		}
		S.TargetFile = File->File;
		S.TargetLineage = File->LineageUrn;
		S.TargetOrigin = File->OriginFt;
		S.TargetHit = Hit.ImpactPoint;
		S.TargetGuid = Guid;
		S.TargetRefs = Found;
		const bool bInSet = S.MsStatus != 200 || S.MsDocs.Contains(File->LineageUrn);
		const TSharedPtr<CelestialAcc::FElementIndex>* Index = S.Indexes.Find(File->LineageUrn);
		const int32 Version = Index && Index->IsValid() ? (*Index)->Version : 0;
		View.IssueNewTargetSub = IC::ShortFile(File->File) + (Version > 0 ? FString::Printf(TEXT("  ·  V%d"), Version) : FString());
		if (!bInSet)
		{
			View.IssueNewTargetSub += TEXT("  ·  NOT IN THE MODEL SET");
			return;
		}
		S.bTargetOk = true;
		// "linked" only as the create sends it: one element, in the file version the model set holds
		View.IssueNewTargetKind = S.TargetRefs.Num() == 1 && IC::MsVersionOf(S, File->LineageUrn, Version) == Version ? 1 : 2;
		return;
	}

	// a send past 150 s of viewer time (a long 429 pause, a token wait, a stalled answer; the pause menu stops this clock): the
	// result says what is known at that step, and the draft's late answers are dropped
	if (View.IssueNewStage == 3) S.SendClock += FMath::Min(FApp::GetDeltaTime(), 0.25);
	if (View.IssueNewStage == 3 && S.Step != 0 && S.Step != 9 && S.SendClock > 150.0)
	{
		const int32 StepWas = S.Step;
		S.Serial = IC::NextSerial();
		S.bBusy = false;
		S.Step = 9;
		if (StepWas >= 3)
		{
			// the job succeeded: the issue exists, only the screenshot was left (the done block below says so)
			if (S.bAttachShot) S.AttachNote = TEXT("no answer in time");
			UE_LOG(LogCelestialIssueCreate, Warning, TEXT("new issue: no answer within 150 s at step %d (issue %s)"), StepWas, *S.IssueId);
		}
		else
		{
			// never went out (a 429 pause, no token): withdrawn, so nothing is created. Sent but not answered: ACC may have it
			const bool bUnsent = StepWas == 1 && S.CreateTicket.IsValid() && !S.CreateTicket->bSent;
			if (bUnsent) S.CreateTicket->bWithdrawn = true;
			View.IssueNewStage = 4;
			View.IssueNewNote = bUnsent ? FString(TEXT("NOT SENT  ·  ACC DID NOT TAKE IT IN TIME  ·  NOTHING WAS CREATED"))
				: StepWas == 1 ? FString(TEXT("ACC DID NOT ANSWER  ·  CHECK ACC BEFORE YOU TRY AGAIN"))
				: FString(TEXT("ACC IS STILL WORKING ON IT  ·  THE ISSUE WILL APPEAR IN THE LIST"));
			View.bIssueNewNoteWarn = true;
			PlayUI(TEXT("UI_Negative"));
			if (Acc && !bUnsent) Acc->SyncNow();
			UE_LOG(LogCelestialIssueCreate, Warning, TEXT("new issue: no answer within 150 s at step %d%s"), StepWas, bUnsent ? TEXT(" (withdrawn unsent)") : TEXT(""));
			return;
		}
	}
	// sending: the job and the screenshot steps run on their answers; the job is polled
	if (View.IssueNewStage == 3 && S.Step == 2 && !S.bBusy && FPlatformTime::Seconds() >= S.NextAt && Acc)
	{
		S.bBusy = true;
		++S.Polls;
		const CelestialAcc::FPlaceModel& Model = S.Config.Models[S.ModelIdx];
		TWeakObjectPtr<UCelestialToolsSubsystem> Self(this);
		FCelestialAccClient::FRequest R;
		R.Url = FString::Printf(TEXT("https://developer.api.autodesk.com/bim360/modelset/v3/containers/%s/modelsets/%s/jobs/%s"),
			*CelestialAutodeskAuth::UrlEncode(S.Config.ProjectId), *CelestialAutodeskAuth::UrlEncode(Model.ModelSetId), *CelestialAutodeskAuth::UrlEncode(S.JobId));
		R.Done = [Self, Serial = S.Serial](const FCelestialAccClient::FResponse& Resp)
		{
			if (!Self.IsValid()) return;
			UCelestialToolsSubsystem* T = Self.Get();
			IC::FNew* NP = IC::Draft(T, Serial);
			if (!NP) return;      // that draft ended: its late answer must not land in the next one
			IC::FNew& N = *NP;
			N.bBusy = false;
			const TSharedPtr<FJsonObject> J = IC::ParseJson(Resp.Text);
			const FString Status = IC::StrField(J, TEXT("status"));
			if (Resp.IsOk() && Status == TEXT("Succeeded"))
			{
				const TArray<TSharedPtr<FJsonValue>>& Ids = IC::ArrField(J, TEXT("createdIssueIds"));
				if (Ids.Num() && Ids[0].IsValid()) N.IssueId = Ids[0]->AsString();
				N.Step = 3;
				N.Polls = 0;
				N.NextAt = FPlatformTime::Seconds() + 1.0;
				T->View.IssueNewProgress = 0.55f;
				T->View.IssueNewNote = TEXT("Created in ACC  ·  finding it");
				UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: job succeeded (%d issue ids)"), Ids.Num());
				return;
			}
			if (Resp.IsOk() && Status == TEXT("Failed"))
			{
				FString Why;
				for (const TSharedPtr<FJsonValue>& E : IC::ArrField(J, TEXT("errors"))) { const TSharedPtr<FJsonObject> EO = E.IsValid() ? E->AsObject() : nullptr; Why = IC::StrField(EO, TEXT("detail")); if (Why.IsEmpty()) Why = IC::StrField(EO, TEXT("title")); if (!Why.IsEmpty()) break; }
				N.Step = 9;
				T->View.IssueNewStage = 4;
				T->View.IssueNewNote = TEXT("ACC COULD NOT CREATE THE ISSUE") + (Why.IsEmpty() ? FString() : TEXT("  ·  ") + Why.Left(140));
				T->View.bIssueNewNoteWarn = true;
				T->PlayUI(TEXT("UI_Negative"));
				UE_LOG(LogCelestialIssueCreate, Warning, TEXT("new issue: job failed: %s"), *Why.Left(300));
				return;
			}
			// still running (or a passing hiccup): again in 2 s, for 90 s
			if (N.SendClock > 90.0)
			{
				N.Step = 9;
				T->View.IssueNewStage = 4;
				T->View.IssueNewNote = TEXT("ACC IS STILL WORKING ON IT  ·  THE ISSUE WILL APPEAR IN THE LIST");
				T->View.bIssueNewNoteWarn = true;
				return;
			}
			N.NextAt = FPlatformTime::Seconds() + 2.0;
			T->View.IssueNewProgress = FMath::Min(0.5f, 0.25f + 0.02f * N.Polls);
		};
		Acc->Send(MoveTemp(R), true);
	}
	if (View.IssueNewStage == 3 && S.Step == 3 && !S.bBusy && FPlatformTime::Seconds() >= S.NextAt && Acc)
	{
		// the job lists no ids (2026-11-11): the new issue is the one on this file, with this title, by this user, pinned here
		S.bBusy = true;
		++S.Polls;
		TWeakObjectPtr<UCelestialToolsSubsystem> Self(this);
		FCelestialAccClient::FRequest R;
		R.bGated = true;
		R.Url = CelestialAcc::BuildIssueListUrl(S.Config.ProjectId, 100, 0, false, CelestialAcc::IsoUtc(S.SentUtc - FTimespan::FromSeconds(180.0)), S.Lineage, TEXT("updatedAt"));
		const FString Me = AutodeskSession().GetUserId();
		R.Done = [Self, Serial = S.Serial, Me](const FCelestialAccClient::FResponse& Resp)
		{
			if (!Self.IsValid()) return;
			UCelestialToolsSubsystem* T = Self.Get();
			IC::FNew* NP = IC::Draft(T, Serial);
			if (!NP) return;      // that draft ended: its late answer must not land in the next one
			IC::FNew& N = *NP;
			N.bBusy = false;
			const TSharedPtr<FJsonObject> J = IC::ParseJson(Resp.Text);      // held: the array below lives inside it
			for (const TSharedPtr<FJsonValue>& V : IC::ArrField(J, TEXT("results")))
			{
				const TSharedPtr<FJsonObject> I = V.IsValid() ? V->AsObject() : nullptr;
				if (!I.IsValid()) continue;
				const FString Id = IC::StrField(I, TEXT("id"));
				const bool bById = !N.IssueId.IsEmpty() && Id == N.IssueId;
				bool bPin = false;
				for (const TSharedPtr<FJsonValue>& DV : IC::ArrField(I, TEXT("linkedDocuments")))
				{
					const TSharedPtr<FJsonObject> D = DV.IsValid() ? DV->AsObject() : nullptr;
					const TSharedPtr<FJsonObject>* Det = nullptr;
					const TSharedPtr<FJsonObject>* Pos = nullptr;
					if (D.IsValid() && D->TryGetObjectField(TEXT("details"), Det) && Det && (*Det)->TryGetObjectField(TEXT("position"), Pos) && Pos)
					{
						double X = 0, Y = 0, Z = 0;
						(*Pos)->TryGetNumberField(TEXT("x"), X);
						(*Pos)->TryGetNumberField(TEXT("y"), Y);
						(*Pos)->TryGetNumberField(TEXT("z"), Z);
						bPin |= FVector(X, Y, Z).Equals(N.PinFt, 0.01);     // 3 mm
					}
				}
				const bool bMine = Me.IsEmpty() || IC::StrField(I, TEXT("createdBy")) == Me;
				if (bById || (bPin && bMine && IC::StrField(I, TEXT("title")) == N.Title))
				{
					N.IssueId = Id;
					double D = 0.0;
					N.DisplayId = I->TryGetNumberField(TEXT("displayId"), D) ? int32(D) : 0;
					N.Step = 4;
					T->View.IssueNewProgress = 0.7f;
					UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: found #%d %s (pin within 3 mm of the one sent)"), N.DisplayId, *Id);
					return;
				}
			}
			if (!N.IssueId.IsEmpty() && N.Polls >= 5)
			{
				// the job named the issue (createdIssueIds, read 2026-11-13) but ACC's list lags: attach the screenshot anyway; the
				// number shows once the sync has it
				N.Step = 4;
				T->View.IssueNewProgress = 0.7f;
				return;
			}
			if (N.Polls >= 20)
			{
				N.Step = 9;
				T->View.IssueNewStage = 4;
				T->View.IssueNewNote = FString(TEXT("CREATED IN ACC  ·  IT WILL APPEAR IN THE LIST IN A MOMENT")) + (N.bAttachShot ? TEXT("  ·  SCREENSHOT NOT ATTACHED") : TEXT(""));
				T->View.bIssueNewNoteWarn = false;
				if (FCelestialAccClient* C = T->AccClient()) C->SyncNow();
				return;
			}
			N.NextAt = FPlatformTime::Seconds() + 3.0;     // ACC indexes the new issue a few seconds later
		};
		Acc->Send(MoveTemp(R), true);
	}
	const bool bShotJpeg = S.Shot.IsValid() && S.Shot->bReady && S.Shot->Jpeg.Num() > 0;
	const bool bShotComing = S.bAttachShot && !bShotJpeg && (S.bShotWanted || (S.Shot.IsValid() && !S.Shot->bReady)) && FPlatformTime::Seconds() - S.ShotWantedAt < 8.0;
	if (View.IssueNewStage == 3 && S.Step == 4 && !S.bBusy && Acc && !bShotComing)
	{
		S.bBusy = true;
		if (!S.bAttachShot || !bShotJpeg)
		{
			if (S.bAttachShot) S.AttachNote = TEXT("no screenshot was taken");
			S.Step = 9;
			S.bBusy = false;
		}
		else
		{
			// the screenshot (Issues attachments flow, the ACC tutorial "upload issue attachments"): the project's root folder,
			// an OSS storage object, a signed S3 upload (no token on it), completed, then attached to the issue
			const FString Pid = S.Config.ProjectId, Hub = S.Config.HubId;
			TWeakObjectPtr<UCelestialToolsSubsystem> Self(this);
			TFunction<void(const FString&)> Fail = [Self, Serial = S.Serial](const FString& Why)
			{
				if (!Self.IsValid()) return;
				IC::FNew* NP = IC::Draft(Self.Get(), Serial);
				if (!NP) return;      // that draft ended: its late answer must not land in the next one
				IC::FNew& N = *NP;
				N.bBusy = false;
				N.AttachNote = Why;
				N.Step = 9;
				UE_LOG(LogCelestialIssueCreate, Warning, TEXT("new issue: screenshot not attached: %s"), *Why);
			};
			if (Hub.IsEmpty()) { Fail(TEXT("no ACC hub in this build's acc-issues.json")); }
			else
			{
				FCelestialAccClient::FRequest Top;
				Top.Url = FString::Printf(TEXT("https://developer.api.autodesk.com/project/v1/hubs/%s/projects/b.%s/topFolders"), *CelestialAutodeskAuth::UrlEncode(Hub), *CelestialAutodeskAuth::UrlEncode(Pid));
				Top.Done = [Self, Serial = S.Serial, Pid, Fail](const FCelestialAccClient::FResponse& Resp)
				{
					if (!Self.IsValid() || !IC::Draft(Self.Get(), Serial)) return;
					UCelestialToolsSubsystem* T = Self.Get();
					FCelestialAccClient* C = T->AccClient();
					if (!C || !Resp.IsOk()) { Fail(FString::Printf(TEXT("top folders HTTP %d"), Resp.Status)); return; }
					FString Root;
					const TSharedPtr<FJsonObject> J = IC::ParseJson(Resp.Text);      // held: the array below lives inside it
					for (const TSharedPtr<FJsonValue>& V : IC::ArrField(J, TEXT("data")))
					{
						const TSharedPtr<FJsonObject> F = V.IsValid() ? V->AsObject() : nullptr;
						const TSharedPtr<FJsonObject>* Attr = nullptr;
						if (!F.IsValid() || !F->TryGetObjectField(TEXT("attributes"), Attr) || !Attr) continue;
						if (IC::StrField(*Attr, TEXT("name")) != TEXT("Project Files") && IC::StrField(*Attr, TEXT("displayName")) != TEXT("Project Files")) continue;
						const TSharedPtr<FJsonObject>* Rel = nullptr;
						const TSharedPtr<FJsonObject>* Parent = nullptr;
						const TSharedPtr<FJsonObject>* Data = nullptr;
						if (F->TryGetObjectField(TEXT("relationships"), Rel) && Rel && (*Rel)->TryGetObjectField(TEXT("parent"), Parent) && Parent && (*Parent)->TryGetObjectField(TEXT("data"), Data) && Data)
							Root = IC::StrField(*Data, TEXT("id"));
					}
					if (Root.IsEmpty()) { Fail(TEXT("no Project Files folder")); return; }
					T->View.IssueNewProgress = 0.78f;
					const FString Uuid = FGuid::NewGuid().ToString(EGuidFormats::DigitsWithHyphensLower);
					// storage: JSON:API
					const TSharedRef<FJsonObject> Body = MakeShared<FJsonObject>();
					const TSharedRef<FJsonObject> JsonApi = MakeShared<FJsonObject>();
					JsonApi->SetStringField(TEXT("version"), TEXT("1.0"));
					Body->SetObjectField(TEXT("jsonapi"), JsonApi);
					const TSharedRef<FJsonObject> Data = MakeShared<FJsonObject>();
					Data->SetStringField(TEXT("type"), TEXT("objects"));
					const TSharedRef<FJsonObject> Attr = MakeShared<FJsonObject>();
					Attr->SetStringField(TEXT("name"), Uuid + TEXT(".jpg"));
					Data->SetObjectField(TEXT("attributes"), Attr);
					const TSharedRef<FJsonObject> Target = MakeShared<FJsonObject>();
					const TSharedRef<FJsonObject> TargetData = MakeShared<FJsonObject>();
					TargetData->SetStringField(TEXT("type"), TEXT("folders"));
					TargetData->SetStringField(TEXT("id"), Root);
					Target->SetObjectField(TEXT("data"), TargetData);
					const TSharedRef<FJsonObject> Rels = MakeShared<FJsonObject>();
					Rels->SetObjectField(TEXT("target"), Target);
					Data->SetObjectField(TEXT("relationships"), Rels);
					Body->SetObjectField(TEXT("data"), Data);
					FCelestialAccClient::FRequest Store;
					Store.Verb = TEXT("POST");
					Store.ContentType = TEXT("application/vnd.api+json");
					Store.Url = FString::Printf(TEXT("https://developer.api.autodesk.com/data/v1/projects/b.%s/storage"), *CelestialAutodeskAuth::UrlEncode(Pid));
					Store.Body = IC::Utf8(CelestialAcc::CompactJson(Body.ToSharedPtr()));
					Store.Done = [Self, Serial, Pid, Fail, Uuid](const FCelestialAccClient::FResponse& SR)
					{
						if (!Self.IsValid() || !IC::Draft(Self.Get(), Serial)) return;
						UCelestialToolsSubsystem* T2 = Self.Get();
						FCelestialAccClient* C2 = T2->AccClient();
						const TSharedPtr<FJsonObject> SJ = IC::ParseJson(SR.Text);
						const TSharedPtr<FJsonObject>* SData = nullptr;
						const FString StorageUrn = SJ.IsValid() && SJ->TryGetObjectField(TEXT("data"), SData) && SData ? IC::StrField(*SData, TEXT("id")) : FString();
						FString Bucket, Key;
						if (!C2 || !SR.IsOk() || !CelestialAcc::ParseStorageUrn(StorageUrn, Bucket, Key)) { Fail(FString::Printf(TEXT("storage HTTP %d"), SR.Status)); return; }
						T2->View.IssueNewProgress = 0.84f;
						FCelestialAccClient::FRequest Sign;
						Sign.Url = FString::Printf(TEXT("https://developer.api.autodesk.com/oss/v2/buckets/%s/objects/%s/signeds3upload"), *CelestialAutodeskAuth::UrlEncode(Bucket), *CelestialAutodeskAuth::UrlEncode(Key));
						Sign.Done = [Self, Serial, Pid, Fail, Uuid, Bucket, Key, StorageUrn](const FCelestialAccClient::FResponse& GR)
						{
							if (!Self.IsValid()) return;
							UCelestialToolsSubsystem* T3 = Self.Get();
							FCelestialAccClient* C3 = T3->AccClient();
							IC::FNew* N3P = IC::Draft(T3, Serial);
							if (!N3P) return;      // that draft ended: its late answer must not land in the next one
							IC::FNew& N3 = *N3P;
							const TSharedPtr<FJsonObject> GJ = IC::ParseJson(GR.Text);
							const FString UploadKey = IC::StrField(GJ, TEXT("uploadKey"));
							const TArray<TSharedPtr<FJsonValue>>& Urls = IC::ArrField(GJ, TEXT("urls"));
							const FString PutUrl = Urls.Num() && Urls[0].IsValid() ? Urls[0]->AsString() : FString();
							if (!C3 || !GR.IsOk() || UploadKey.IsEmpty() || !PutUrl.StartsWith(TEXT("https://")) || !N3.Shot.IsValid()) { Fail(FString::Printf(TEXT("signed upload HTTP %d"), GR.Status)); return; }
							FCelestialAccClient::FRequest Put;
							Put.Verb = TEXT("PUT");
							Put.Url = PutUrl;
							Put.bBearer = false;      // a signed S3 URL: never the token
							Put.Body = N3.Shot->Jpeg;
							Put.TimeoutSec = 60.f;
							Put.Done = [Self, Serial, Pid, Fail, Uuid, Bucket, Key, StorageUrn, UploadKey](const FCelestialAccClient::FResponse& PR)
							{
								if (!Self.IsValid() || !IC::Draft(Self.Get(), Serial)) return;
								UCelestialToolsSubsystem* T4 = Self.Get();
								FCelestialAccClient* C4 = T4->AccClient();
								if (!C4 || !PR.IsOk()) { Fail(FString::Printf(TEXT("upload HTTP %d"), PR.Status)); return; }
								T4->View.IssueNewProgress = 0.9f;
								FCelestialAccClient::FRequest Done;
								Done.Verb = TEXT("POST");
								Done.ContentType = TEXT("application/json");
								Done.Url = FString::Printf(TEXT("https://developer.api.autodesk.com/oss/v2/buckets/%s/objects/%s/signeds3upload"), *CelestialAutodeskAuth::UrlEncode(Bucket), *CelestialAutodeskAuth::UrlEncode(Key));
								const TSharedRef<FJsonObject> DB = MakeShared<FJsonObject>();
								DB->SetStringField(TEXT("uploadKey"), UploadKey);
								Done.Body = IC::Utf8(CelestialAcc::CompactJson(DB.ToSharedPtr()));
								Done.Done = [Self, Serial, Pid, Fail, Uuid, Key, StorageUrn](const FCelestialAccClient::FResponse& CR)
								{
									if (!Self.IsValid()) return;
									UCelestialToolsSubsystem* T5 = Self.Get();
									FCelestialAccClient* C5 = T5->AccClient();
									IC::FNew* N5P = IC::Draft(T5, Serial);
									if (!N5P) return;      // that draft ended: its late answer must not land in the next one
									IC::FNew& N5 = *N5P;
									if (!C5 || !CR.IsOk()) { Fail(FString::Printf(TEXT("upload completion HTTP %d"), CR.Status)); return; }
									T5->View.IssueNewProgress = 0.95f;
									const TSharedRef<FJsonObject> AB = MakeShared<FJsonObject>();
									AB->SetStringField(TEXT("domainEntityId"), N5.IssueId);
									const TSharedRef<FJsonObject> Att = MakeShared<FJsonObject>();
									Att->SetStringField(TEXT("attachmentId"), Uuid);
									const FDateTime Local = FDateTime::Now();
									Att->SetStringField(TEXT("displayName"), FString::Printf(TEXT("Immersive Viewer %04d-%02d-%02d %02d%02d.jpg"), Local.GetYear(), Local.GetMonth(), Local.GetDay(), Local.GetHour(), Local.GetMinute()));
									Att->SetStringField(TEXT("fileName"), Key);
									Att->SetStringField(TEXT("attachmentType"), TEXT("issue-attachment"));
									Att->SetStringField(TEXT("storageUrn"), StorageUrn);
									AB->SetArrayField(TEXT("attachments"), { MakeShared<FJsonValueObject>(Att) });
									FCelestialAccClient::FRequest Attach;
									Attach.Verb = TEXT("POST");
									Attach.ContentType = TEXT("application/json");
									Attach.Url = FString::Printf(TEXT("https://developer.api.autodesk.com/construction/issues/v1/projects/%s/attachments"), *CelestialAutodeskAuth::UrlEncode(Pid));
									Attach.bGated = true;
									Attach.Body = IC::Utf8(CelestialAcc::CompactJson(AB.ToSharedPtr()));
									Attach.Done = [Self, Serial, Fail](const FCelestialAccClient::FResponse& AR)
									{
										if (!Self.IsValid()) return;
										IC::FNew* N6P = IC::Draft(Self.Get(), Serial);
										if (!N6P) return;      // that draft ended: its late answer must not land in the next one
										IC::FNew& N6 = *N6P;
										if (!AR.IsOk()) { Fail(FString::Printf(TEXT("attach HTTP %d"), AR.Status)); return; }
										N6.bBusy = false;
										N6.Step = 9;
										N6.AttachNote.Reset();
										UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: screenshot attached"));
									};
									C5->Send(MoveTemp(Attach), true);
								};
								C4->Send(MoveTemp(Done), true);
							};
							C3->Send(MoveTemp(Put), true);
						};
						C2->Send(MoveTemp(Sign), true);
					};
					C->Send(MoveTemp(Store), true);
				};
				Acc->Send(MoveTemp(Top), true);
			}
		}
	}
	if (View.IssueNewStage == 3 && S.Step == 9)
	{
		// done: the list shows it at the next sync (asked now), with its pin
		View.IssueNewStage = 4;
		View.IssueNewProgress = 1.f;
		View.IssueNewNote = (S.DisplayId > 0 ? FString::Printf(TEXT("ISSUE #%d CREATED IN ACC"), S.DisplayId) : FString(TEXT("ISSUE CREATED IN ACC")))
			+ (S.AttachNote.IsEmpty() ? (S.bAttachShot ? FString(TEXT("  ·  SCREENSHOT ATTACHED")) : FString()) : TEXT("  ·  SCREENSHOT NOT ATTACHED"));
		View.bIssueNewNoteWarn = false;
		PlayUI(TEXT("UI_Confirm"));
		FCelestialDualSense::Get().Pulse(0.5f, 0.08f);
		if (Acc) Acc->SyncNow();
		UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: done #%d %s%s"), S.DisplayId, *S.IssueId, S.AttachNote.IsEmpty() ? TEXT("") : *(TEXT(" (screenshot: ") + S.AttachNote + TEXT(")")));
	}
}

// --- placing and creating ----------------------------------------------------------------------------------------------------------



void UCelestialToolsSubsystem::NewIssueCommand(const TArray<FString>& Args)
{
	IC::FNew& S = IC::New(this);
	FCelestialAccClient* Acc = AccClient();
	const FString Verb = Args.Num() > 1 ? Args[1].ToLower() : FString(TEXT("form"));
	auto Place = [&]() -> bool
	{
		if (View.IssueNewStage != 1) return false;
		if (!S.bTargetOk)
		{
			View.IssueNewNote = View.IssueNewTargetSub.Contains(TEXT("MODEL SET")) ? TEXT("This file is not in the model set: aim at another model's element") : TEXT("Aim at a model element");
			PlayUI(TEXT("UI_Negative"));
			return false;
		}
		S.File = S.TargetFile;
		S.Lineage = S.TargetLineage;
		S.ActorGuid = S.TargetGuid;
		S.PinCm = S.TargetHit;
		S.PinFt = CelestialAcc::UeToInternalFt(S.TargetHit, S.TargetOrigin);
		S.RefCount = S.TargetRefs.Num();
		S.ObjectId = S.RefCount == 1 ? S.TargetRefs[0].ObjectId : -1;
		S.ExternalId = S.RefCount == 1 ? S.TargetRefs[0].ExternalId : FString();
		const TSharedPtr<CelestialAcc::FElementIndex>* Index = S.Indexes.Find(S.Lineage);
		S.IndexVersion = Index && Index->IsValid() ? (*Index)->Version : 0;
		S.bIndexed = Index && Index->IsValid();
		S.bPlaced = true;
		// a pin placed again: the earlier pin's view never goes with this one (its thumbnail, texture and pixels go)
		if (UTexture2D* Old = View.IssueNewShot.Get()) HomeTextures.Remove(Old);
		View.IssueNewShot.Reset();
		View.bIssueNewShotLarge = false;
		IC::DropShot(S);
		if (S.bAttachShot && UCelestialToolsSubsystem::IsCaptureBlocked()) S.bAttachShot = false;
		if (S.bAttachShot) IC::AskScreenshot(S);
		IC::AskModelSet(this, S, Acc);     // only when the first answer did not come or was not 200
		IC::FillOptions(S, Acc);
		View.IssueNewStage = 2;
		View.IssueFormSel = 0;
		View.IssueNewNote.Reset();
		View.bIssueNewNoteWarn = false;
		IC::BuildForm(View, S);
		// the form: the view holds still again (the sticks are the camera's only while aiming)
		if (APlayerController* PC = PlayerController()) { PC->SetIgnoreMoveInput(true); PC->SetIgnoreLookInput(true); S.bCameraFree = false; }
		PlayUI(TEXT("UI_Confirm"));
		FCelestialDualSense::Get().Pulse(0.35f, 0.05f);
		UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: pin on %s at UE (%.1f, %.1f, %.1f) cm = Revit internal (%.4f, %.4f, %.4f) ft, IFC %s, %d ACC element(s)%s"),
			*S.File, S.PinCm.X, S.PinCm.Y, S.PinCm.Z, S.PinFt.X, S.PinFt.Y, S.PinFt.Z, *S.ActorGuid, S.RefCount,
			S.ObjectId >= 0 ? *FString::Printf(TEXT(", objectId %d"), S.ObjectId) : TEXT(", not linked"));
		return true;
	};
	auto Body = [&](FString& OutError) -> FString
	{
		CelestialAcc::FNewIssueBody B;
		B.Title = S.Title;
		B.Description = S.Description;
		B.Location = S.Location;
		B.Status = S.Statuses.IsValidIndex(S.StatusIdx) ? S.Statuses[S.StatusIdx] : FString(TEXT("open"));
		if (S.Types.IsValidIndex(S.TypeIdx)) { B.TypeId = S.Types[S.TypeIdx].TypeId; B.SubtypeId = S.Types[S.TypeIdx].SubtypeId; }
		if (S.People.IsValidIndex(S.PersonIdx)) B.AssignedTo = S.People[S.PersonIdx].Id;
		B.DueDate = IC::DueIso(S.DueDays);
		B.PinFt = S.PinFt;
		// the file version and view the model set holds; a dry test without ACC takes the ones the index was exported for
		const IC::FMsDoc* Doc = S.MsDocs.Find(S.Lineage);
		const TSharedPtr<CelestialAcc::FElementIndex>* Index = S.Indexes.Find(S.Lineage);
		if (Doc) { B.DocumentVersionUrn = Doc->VersionUrn; B.ViewableName = Doc->ViewableName; }
		else if (S.bDry && Index && Index->IsValid()) { B.DocumentVersionUrn = (*Index)->VersionUrn; B.ViewableName = (*Index)->ViewableName; }
		// the element link only when the index is of that very version (dbIds change between versions): the form's own rule
		if (S.ObjectId >= 0 && IC::MsVersionOf(S, S.Lineage, S.IndexVersion) == S.IndexVersion) { B.ObjectId = S.ObjectId; B.ExternalId = S.ExternalId; }
		if (S.Title.TrimStartAndEnd().IsEmpty()) OutError = TEXT("A title is needed");
		else if (B.TypeId.IsEmpty() && !S.bDry) OutError = TEXT("A type is needed");
		else if (B.DocumentVersionUrn.IsEmpty()) OutError = S.MsStatus == 1 ? FString(TEXT("Reading the model set from ACC..."))
			: S.MsStatus == 200 ? FString(TEXT("This file is not in the model set"))
			: S.MsHttp <= 0 ? FString(TEXT("ACC did not answer for the model set: asking again, R2 in a moment"))
			: FString::Printf(TEXT("ACC did not give the model set (HTTP %d): asking again, R2 in a moment"), S.MsHttp);
		return CelestialAcc::BuildCreateBody(B);
	};
	auto Create = [&](const FString& DryFile)
	{
		if (View.IssueNewStage != 2) return;
		FString Err;
		const FString Json = Body(Err);
		if (!Err.IsEmpty())
		{
			if (S.MsStatus == 3) IC::AskModelSet(this, S, Acc);     // a failed model-set answer is asked again (the note says so)
			View.IssueNewNote = Err;
			View.bIssueNewNoteWarn = true;
			PlayUI(TEXT("UI_Negative"));
			IC::BuildForm(View, S);
			return;
		}
		if (!DryFile.IsEmpty())
		{
			// the body the create would send, for review (the skill's dry-run rule): data only, no token
			FFileHelper::SaveStringToFile(Json, *DryFile, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
			UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: dry run -> %s (%d chars), nothing sent"), *DryFile, Json.Len());
			View.IssueNewNote = TEXT("Dry run: the issue was written to a file, not sent");
			return;
		}
		if (!Acc || S.bDry) { View.IssueNewNote = TEXT("Sign in with Autodesk to create it"); View.bIssueNewNoteWarn = true; return; }
		// every create is a person's R2 (or Ctrl+Enter): never a scripted run (its pad presses are scripted too), never the console
		// or the MCP bridge (an editor PIE resumes the developer's stored session). lecg.Issues.ScriptedCreate 1 allows a test write
		FString ScriptArg;
		const bool bScripted = FParse::Value(FCommandLine::Get(), TEXT("LECGScript="), ScriptArg);
		if ((bScripted || !IC::FromPerson()) && CVarIssueScriptedCreate.GetValueOnGameThread() == 0)
		{
			View.IssueNewNote = bScripted ? TEXT("Scripted runs never write to ACC") : TEXT("Only R2 on the pad (or Ctrl+Enter) creates it in ACC");
			View.bIssueNewNoteWarn = true;
			UE_LOG(LogCelestialIssueCreate, Warning, TEXT("new issue: create refused (%s; lecg.Issues.ScriptedCreate 0)"), bScripted ? TEXT("a scripted run") : TEXT("not a pad or keyboard press"));
			return;
		}
		S.JobId.Reset();
		S.IssueId.Reset();
		S.Error.Reset();
		S.AttachNote.Reset();
		S.DisplayId = 0;
		S.Polls = 0;
		S.bBusy = false;
		const CelestialAcc::FPlaceModel& Model = S.Config.Models[S.ModelIdx];
		S.Step = 1;
		S.SentUtc = FDateTime::UtcNow();
		S.SendClock = 0.0;
		S.CreateTicket = MakeShared<FCelestialAccClient::FTicket>();
		View.IssueNewStage = 3;
		View.IssueNewProgress = 0.12f;
		View.IssueNewNote = TEXT("Creating in ACC...");
		View.bIssueNewNoteWarn = false;
		PlayUI(TEXT("UI_Confirm"));
		TWeakObjectPtr<UCelestialToolsSubsystem> Self(this);
		FCelestialAccClient::FRequest R;
		R.Verb = TEXT("POST");
		R.ContentType = TEXT("application/json");
		R.Url = FString::Printf(TEXT("https://developer.api.autodesk.com/bim360/modelset/v3/containers/%s/modelsets/%s/issues"),
			*CelestialAutodeskAuth::UrlEncode(S.Config.ProjectId), *CelestialAutodeskAuth::UrlEncode(Model.ModelSetId));
		R.Body = IC::Utf8(Json);
		R.Ticket = S.CreateTicket;
		R.Done = [Self, Serial = S.Serial](const FCelestialAccClient::FResponse& Resp)
		{
			if (!Self.IsValid()) return;
			UCelestialToolsSubsystem* T = Self.Get();
			IC::FNew* NP = IC::Draft(T, Serial);
			if (!NP) return;      // that draft ended: its late answer must not land in the next one
			IC::FNew& N = *NP;
			const TSharedPtr<FJsonObject> J = IC::ParseJson(Resp.Text);
			if (Resp.Status == 202 || Resp.Status == 200 || Resp.Status == 201)
			{
				N.JobId = IC::StrField(J, TEXT("jobId"));
				const TArray<TSharedPtr<FJsonValue>>& Ids = IC::ArrField(J, TEXT("createdIssueIds"));
				if (Ids.Num() && Ids[0].IsValid()) N.IssueId = Ids[0]->AsString();
				N.Step = N.JobId.IsEmpty() ? 3 : 2;
				N.NextAt = FPlatformTime::Seconds() + 1.5;
				T->View.IssueNewProgress = 0.25f;
				T->View.IssueNewNote = TEXT("ACC is creating it...");
				UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: Model Coordination answered %d, job %s"), Resp.Status, *N.JobId);
				return;
			}
			N.Step = 9;
			T->View.IssueNewStage = 4;
			T->View.bIssueNewNoteWarn = true;
			FString Detail = IC::StrField(J, TEXT("detail"));
			for (const TSharedPtr<FJsonValue>& E : IC::ArrField(J, TEXT("errors"))) { const FString D = IC::StrField(E.IsValid() ? E->AsObject() : nullptr, TEXT("detail")); if (!D.IsEmpty()) { Detail = D; break; } }
			// the rule: a 403 is the user's ACC role, said plainly and never retried
			T->View.IssueNewNote = Resp.Status == 403 ? FString(TEXT("YOUR ACC ROLE CANNOT CREATE ISSUES HERE"))
				: Resp.Status == 401 || Resp.Status == -1 ? FString(TEXT("SIGN IN AGAIN TO CREATE ISSUES"))
				: Resp.Status == 400 ? TEXT("ACC REFUSED THE ISSUE") + (Detail.IsEmpty() ? FString() : TEXT("  ·  ") + Detail.Left(140))
				: Resp.Status == 429 ? FString(TEXT("ACC ASKED TO WAIT  ·  TRY AGAIN IN A MINUTE"))
				: FString::Printf(TEXT("ACC DID NOT CONFIRM (HTTP %d)  ·  CHECK ACC BEFORE YOU TRY AGAIN"), Resp.Status);
			T->PlayUI(TEXT("UI_Negative"));
			UE_LOG(LogCelestialIssueCreate, Warning, TEXT("new issue: Model Coordination answered %d: %s"), Resp.Status, *Detail.Left(300));
		};
		Acc->Send(MoveTemp(R), true);
		UE_LOG(LogCelestialIssueCreate, Display, TEXT("new issue: sent to Model Coordination (%s, %s)"), *Model.ModelSetName, *S.File);
	};
	auto Pick = [&](const FString& Field, int32 Dir)
	{
		if (Field == TEXT("type") && S.Types.Num()) S.TypeIdx = (S.TypeIdx + Dir + S.Types.Num()) % S.Types.Num();
		else if (Field == TEXT("status") && S.Statuses.Num()) S.StatusIdx = (S.StatusIdx + Dir + S.Statuses.Num()) % S.Statuses.Num();
		else if (Field == TEXT("assignee")) { const int32 N = S.People.Num() + 1; S.PersonIdx = ((S.PersonIdx + 1 + Dir) % N + N) % N - 1; }
		else if (Field == TEXT("due")) S.DueDays = FMath::Clamp(S.DueDays + Dir, -1, 365);
		else if (Field == TEXT("screenshot"))
		{
			S.bAttachShot = !S.bAttachShot;
			// on again with no picture of this pin (none taken, or it failed): the view now - the form holds the camera where the pin was
			if (S.bAttachShot && !S.Shot.IsValid() && !S.bShotWanted)
			{
				if (UCelestialToolsSubsystem::IsCaptureBlocked()) S.bAttachShot = false;
				else IC::AskScreenshot(S);
			}
		}
		IC::BuildForm(View, S);
	};
	// the verbs (lecg.Issues new <verb>): the pad calls them too, so a scripted test runs the very same paths
	if (Verb == TEXT("begin") || Verb == TEXT("dry"))
	{
		S.bDry = Verb == TEXT("dry");
		if (!View.bIssues) SetIssues(true);
		BeginNewIssue();
	}
	else if (Verb == TEXT("place")) Place();
	else if (Verb == TEXT("aim") && Args.Num() >= 8)
	{
		S.bAimOverride = true;
		S.AimFrom = FVector(FCString::Atod(*Args[2]), FCString::Atod(*Args[3]), FCString::Atod(*Args[4]));
		S.AimTo = FVector(FCString::Atod(*Args[5]), FCString::Atod(*Args[6]), FCString::Atod(*Args[7]));
	}
	else if (Verb == TEXT("set") && Args.Num() > 2)
	{
		const FString Field = Args[2].ToLower();
		TArray<FString> Rest;
		for (int32 i = 3; i < Args.Num(); ++i) Rest.Add(Args[i]);
		const FString Value = FString::Join(Rest, TEXT(" "));
		if (Field == TEXT("title")) S.Title = Value.Left(255);
		else if (Field == TEXT("description")) S.Description = Value.Left(4000);
		else if (Field == TEXT("location")) S.Location = Value.Left(255);
		IC::BuildForm(View, S);
	}
	else if (Verb == TEXT("pick") && Args.Num() > 2) Pick(Args[2].ToLower(), Args.Num() > 3 && Args[3] == TEXT("-") ? -1 : 1);
	else if (Verb == TEXT("create")) Create(Args.Num() > 3 && Args[2].ToLower() == TEXT("dry") ? Args[3] : FString());
	else if (Verb == TEXT("cancel")) EndNewIssue();
	else if (Verb == TEXT("shot")) { if (View.IssueNewShot.IsValid()) View.bIssueNewShotLarge = !View.bIssueNewShotLarge; }
	// the pad's own verbs (TickNewIssueInput)
	else if (Verb == TEXT("press"))
	{
		// Cross / Enter on the focused row
		if (View.IssueNewStage == 1) { Place(); return; }
		if (View.IssueNewStage != 2 || !View.IssueForm.IsValidIndex(View.IssueFormSel)) return;
		const FCelestialToolsView::FIssueFormRow Row = View.IssueForm[View.IssueFormSel];
		TWeakObjectPtr<UCelestialToolsSubsystem> Self(this);
		auto TextField = [&](const TCHAR* Eyebrow, FString* Field, const TCHAR* Placeholder, int32 Max)
		{
			const int32 FieldIdx = Field == &S.Title ? 0 : Field == &S.Description ? 1 : 2;
			OpenFreeTextEntry(Eyebrow, *Field, TEXT("Typed with the pad  ·  R2 done  ·  Circle cancel"), Placeholder, Max, [Self, Serial = S.Serial, FieldIdx](const FString& Text)
			{
				if (!Self.IsValid()) return;
				IC::FNew* NP = IC::Draft(Self.Get(), Serial);
				if (!NP) return;      // that draft ended: its late answer must not land in the next one
				IC::FNew& N = *NP;
				(FieldIdx == 0 ? N.Title : FieldIdx == 1 ? N.Description : N.Location) = Text;
				IC::BuildForm(Self->View, N);
			});
		};
		if (Row.Label == TEXT("Title")) TextField(TEXT("ISSUE TITLE"), &S.Title, TEXT("What is wrong here"), 255);
		else if (Row.Label == TEXT("Description")) TextField(TEXT("DESCRIPTION"), &S.Description, TEXT("Details for whoever fixes it"), 2000);
		else if (Row.Label == TEXT("Location")) TextField(TEXT("LOCATION"), &S.Location, TEXT("Level, room or grid"), 255);
		else if (Row.Label == TEXT("Type")) Pick(TEXT("type"), 1);
		else if (Row.Label == TEXT("Status")) Pick(TEXT("status"), 1);
		else if (Row.Label == TEXT("Assigned to")) Pick(TEXT("assignee"), 1);
		else if (Row.Label == TEXT("Due date")) Pick(TEXT("due"), 1);
		else if (Row.Label == TEXT("Screenshot")) Pick(TEXT("screenshot"), 1);
		else if (Row.bAction) Create(FString());
		if (Row.bPicker || Row.Label == TEXT("Screenshot")) PlayUI(TEXT("UI_Tick"));
		return;
	}
	else if (Verb == TEXT("side") && Args.Num() > 2 && View.IssueNewStage == 2 && View.IssueForm.IsValidIndex(View.IssueFormSel))
	{
		// D-pad left / right on a picker row
		const FString L = View.IssueForm[View.IssueFormSel].Label;
		const int32 Dir = Args[2] == TEXT("-") ? -1 : 1;
		const FString Field = L == TEXT("Type") ? TEXT("type") : L == TEXT("Status") ? TEXT("status") : L == TEXT("Assigned to") ? TEXT("assignee")
			: L == TEXT("Due date") ? TEXT("due") : L == TEXT("Screenshot") ? TEXT("screenshot") : FString();
		if (!Field.IsEmpty()) { Pick(Field, Dir); PlayUI(TEXT("UI_Tick")); }
	}
	// the state, for tests (never a token: the form and the placement)
	FString Rows;
	for (const FCelestialToolsView::FIssueFormRow& R : View.IssueForm)
	{
		Rows += FString::Printf(TEXT(" | %s%s=%s"), *R.Label, R.bMissing ? TEXT("*") : TEXT(""), R.bText ? *FString::Printf(TEXT("(%d characters)"), R.Value.Len()) : *R.Value);
	}
	UE_LOG(LogCelestialIssueCreate, Display, TEXT("lecg.Issues new %s: stage %d, target '%s' '%s' kind %d, model set %d (%d files), %d indexes, shot %d%s, note '%s'%s"), *Verb,
		View.IssueNewStage, *View.IssueNewTarget, *View.IssueNewTargetSub, View.IssueNewTargetKind, S.MsStatus, S.MsDocs.Num(), S.Indexes.Num(),
		S.Shot.IsValid() && S.Shot->bReady ? S.Shot->Jpeg.Num() : -1, S.Shot.IsValid() && S.Shot->bReady ? *FString::Printf(TEXT(" (%dx%d)"), S.Shot->Width, S.Shot->Height) : TEXT(""),
		*View.IssueNewNote, *Rows);
}

void UCelestialToolsSubsystem::TickNewIssueInput(APlayerController* PC)
{
	if (!PC || View.IssueNewStage == 0) return;
	if (PadPressed.Contains(EKeys::Gamepad_Special_Right.GetFName())) { SetPauseOpen(true); return; }     // Options: the menu, over the keyboard too
	if (View.TextEntry.bOpen && View.TextEntry.bFreeText) { TickTextEntry(PC, FApp::GetDeltaTime()); return; }
	auto Pressed = [&](const FKey& K) { return PadPressed.Contains(K.GetFName()); };
	auto Key = [&](const FKey& K) { return PC->WasInputKeyJustPressed(K); };
	IC::FNew& S = IC::New(this);
	TArray<FString> Args = { TEXT("new") };
	TGuardValue<bool> Person(IC::FromPerson(), true);     // the verbs below come from a press (the console's never do)
	const bool bBack = Pressed(EKeys::Gamepad_FaceButton_Right) || TakeEsc(PC);
	if (View.IssueNewStage == 3 && bBack)
	{
		// sending: the user may leave; ACC finishes on its own and the list shows the issue at the next sync
		ShowToast(TEXT("Still creating in ACC: the issue will appear in the list"));
		if (FCelestialAccClient* C = AccClient()) C->SyncNow();
		EndNewIssue();
		PlayUI(TEXT("UI_Close"));
		return;
	}
	if (View.IssueNewStage == 1)
	{
		if (bBack)
		{
			// back to the list; a form already typed asks once
			if (!S.Title.IsEmpty() || !S.Description.IsEmpty())
			{
				if (FPlatformTime::Seconds() - S.DiscardAskedAt > 2.5) { S.DiscardAskedAt = FPlatformTime::Seconds(); ShowToast(TEXT("Circle again drops this issue")); PlayUI(TEXT("UI_Negative")); return; }
			}
			EndNewIssue();
			PlayUI(TEXT("UI_Close"));
			return;
		}
		if (Pressed(EKeys::Gamepad_FaceButton_Bottom) || Key(EKeys::Enter)) { Args.Add(TEXT("press")); NewIssueCommand(Args); return; }
		// aiming walks and looks as the walk does: the pad's sticks reach the character only through TickGamepad, which the Issues
		// mode skips, so they are fed here with the walk's shaping (CelestialGamepad.cpp: radial dead zone 0.16 / 0.14, exponent
		// 1.2 / 1.8, 170 / 115 deg/s at full deflection). The keyboard and mouse reach the character directly
		auto ShapeStick = [](FVector2D V, float Dead, float Exponent)
		{
			const double Len = V.Size();
			if (Len <= Dead) return FVector2D::ZeroVector;
			return V / Len * FMath::Pow(FMath::Clamp((Len - Dead) / (1.0 - Dead), 0.0, 1.0), double(Exponent));
		};
		const FVector2D Move = ShapeStick(FVector2D(PadAnalog.FindRef(EKeys::Gamepad_LeftX.GetFName()), PadAnalog.FindRef(EKeys::Gamepad_LeftY.GetFName())), 0.16f, 1.2f);
		if (!Move.IsNearlyZero()) Inject(PC, ActMove, FInputActionValue(Move));
		const FVector2D Look = ShapeStick(FVector2D(PadAnalog.FindRef(EKeys::Gamepad_RightX.GetFName()), PadAnalog.FindRef(EKeys::Gamepad_RightY.GetFName())), 0.14f, 1.8f);
		if (!Look.IsNearlyZero())
		{
			const double Dt = FApp::GetDeltaTime();
			Inject(PC, ActLook, FInputActionValue(FVector2D(Look.X * 170.0 * Dt, -Look.Y * 115.0 * Dt)));
		}
		return;
	}
	if (View.IssueNewStage == 2)
	{
		if (View.bIssueNewShotLarge) { if (bBack || Pressed(EKeys::Gamepad_FaceButton_Left) || Key(EKeys::C)) { View.bIssueNewShotLarge = false; PlayUI(TEXT("UI_Close")); } return; }
		if (bBack)
		{
			// one layer back: aim again (what is typed stays; the next Cross moves the pin)
			View.IssueNewStage = 1;
			View.IssueNewNote.Reset();
			View.bIssueNewNoteWarn = false;
			if (APlayerController* P = PlayerController()) { P->ResetIgnoreMoveInput(); P->ResetIgnoreLookInput(); S.bCameraFree = true; }
			PlayUI(TEXT("UI_Close"));
			return;
		}
		const int32 N = View.IssueForm.Num();
		if (Pressed(EKeys::Gamepad_DPad_Up) || Key(EKeys::Up)) { View.IssueFormSel = (View.IssueFormSel + N - 1) % FMath::Max(1, N); PlayUI(TEXT("UI_Hover")); }
		else if (Pressed(EKeys::Gamepad_DPad_Down) || Key(EKeys::Down)) { View.IssueFormSel = (View.IssueFormSel + 1) % FMath::Max(1, N); PlayUI(TEXT("UI_Hover")); }
		else if (Pressed(EKeys::Gamepad_DPad_Left) || Key(EKeys::Left)) { Args.Append({ TEXT("side"), TEXT("-") }); NewIssueCommand(Args); }
		else if (Pressed(EKeys::Gamepad_DPad_Right) || Key(EKeys::Right)) { Args.Append({ TEXT("side"), TEXT("+") }); NewIssueCommand(Args); }
		else if (Pressed(EKeys::Gamepad_RightTrigger) || (Key(EKeys::Enter) && PC->IsInputKeyDown(EKeys::LeftControl))) { Args.Add(TEXT("create")); NewIssueCommand(Args); }
		else if (Pressed(EKeys::Gamepad_FaceButton_Bottom) || Key(EKeys::Enter)) { Args.Add(TEXT("press")); NewIssueCommand(Args); }
		else if ((Pressed(EKeys::Gamepad_FaceButton_Left) || Key(EKeys::C)) && View.IssueNewShot.IsValid()) { View.bIssueNewShotLarge = true; PlayUI(TEXT("UI_Open")); }
		return;
	}
	if (View.IssueNewStage == 4 && (bBack || Pressed(EKeys::Gamepad_FaceButton_Bottom) || Key(EKeys::Enter)))
	{
		// back to the list, on the new issue when the sync has it
		const FString NewId = S.IssueId;
		EndNewIssue();
		if (!NewId.IsEmpty())
		{
			const int32 Row = View.IssueRows.IndexOfByPredicate([&NewId](const FCelestialToolsView::FIssueRow& R) { return R.Id == NewId; });
			if (Row != INDEX_NONE) View.IssueSel = Row;
		}
		PlayUI(TEXT("UI_Close"));
	}
}
