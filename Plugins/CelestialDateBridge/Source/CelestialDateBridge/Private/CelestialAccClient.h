#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

/**
 * The viewer's own ACC client: issues, deltas, deleted issues, comments, attachments, people and pin placement, read with the
 * signed-in user's token (phase B of the viewer's design spec). It is a
 * port of the dashboard's issues feed (the Hermosillo Dashboard's lib/acc/issuesFeed/*.ts) and produces the same snapshot
 * (schema lecg-acc-issues@1), so CelestialIssues.cpp reads either one; the viewer no longer needs the feed or the dashboard.
 *
 * Security model of this file:
 *  - The bearer token goes to https://developer.api.autodesk.com only (Send refuses any other host). Signed OSS URLs are fetched
 *    without it; downloads ask for Autodesk's CDN (useCdn=true), so the viewer talks to *.autodesk.com. One exception: the new
 *    issue's screenshot upload, which OSS signs as an S3 URL (Autodesk's storage on amazonaws.com) - a PUT with no token.
 *  - Logs carry a status and an endpoint path, never a query string, a body, a token or a signed URL.
 *  - The disk cache (<LOCALAPPDATA>/LECG/ImmersiveViewer/IssuesCache/<project>/) holds the snapshot and its images only: names,
 *    never emails (the Admin API's people stay in memory), never a URL that carries a signature. Sign-out deletes it.
 *  - Writes (the create flow) are the signed-in user's own action; the client never writes by itself.
 */
namespace CelestialAcc
{
	// --- pure helpers (Tests/CelestialAccClientTests.cpp) ---------------------------------------------------------------------
	/** Revit UniqueId (ACC externalId "<episode guid>-<8 hex element id>") -> IFC GUID (22 chars), the Datasmith actor's
	 *  Element*IfcGUID. Empty when it is not a UniqueId. Same as placement.ts revitUniqueIdToIfcGuid (161/161 vs APS). */
	FString UniqueIdToIfcGuid(const FString& UniqueId);
	/** Revit internal feet -> UE cm for one file's import (originFt at the UE origin, Y flipped), and back. */
	FVector InternalFtToUe(const FVector& PointFt, const FVector& OriginFt);
	FVector UeToInternalFt(const FVector& PointCm, const FVector& OriginFt);
	FVector InternalDirToUe(const FVector& Dir);

	struct FFramed
	{
		FVector Eye = FVector::ZeroVector, Target = FVector::ZeroVector, Up = FVector::UpVector;
		double FovDeg = 50.0;
		bool bAccMode = false;     // "acc": ACC's own perspective camera already held the pin; else "acc-direction"
	};
	/** placement.ts frameOnPin: ACC's camera when it is a perspective view holding the pin, else the pin framed along ACC's viewing
	 *  direction (8-150 m). NaN = a value ACC did not give. */
	FFramed FrameOnPin(const FVector& Eye, const FVector& Target, const FVector& Up, const FVector& Pin, bool bOrtho, double OrthoHeightCm,
		double FovDeg, double Aspect);

	/** Retry-After: delta-seconds or an HTTP date. < 0 when absent or unreadable. */
	double ParseRetryAfter(const FString& Value, const FDateTime& NowUtc);
	/** ISO 8601 UTC with milliseconds, as JavaScript's toISOString ("2026-11-13T10:55:13.790Z"). */
	FString IsoUtc(const FDateTime& Utc);
	/** The later of two ISO times (an unreadable one loses). */
	FString MaxIso(const FString& A, const FString& B);
	/** feedState.ts deltaSince: the watermark minus the overlap, or "" (no watermark: a full list). */
	FString DeltaSince(const FString& Watermark, double OverlapSec = 120.0);
	/** urn:adsk.objects:os.object:<bucket>/<object key> */
	bool ParseStorageUrn(const FString& Urn, FString& OutBucket, FString& OutKey);
	FString SnapshotFileName(const FString& IssueId, const FString& SnapshotUrn);
	FString MediaKey(const TSharedPtr<FJsonObject>& Attachment);
	FString MediaFileName(const TSharedPtr<FJsonObject>& Attachment);
	bool IsImageAttachment(const TSharedPtr<FJsonObject>& Attachment);
	/** issueListQuery.ts buildIssueListUrl (never sends fields=: it marks every issue deleted and drops thousands). */
	FString BuildIssueListUrl(const FString& ProjectId, int32 Limit, int32 Offset, bool bDeleted, const FString& UpdatedSince,
		const FString& LinkedDocumentUrn, const FString& SortBy);
	FString CompactJson(const TSharedPtr<FJsonObject>& Object);
	FString CompactJson(const TArray<TSharedPtr<FJsonValue>>& Array);

	// --- the rate gate (rateGate.ts) ------------------------------------------------------------------------------------------
	/** ACC Issues v1 allows 500 requests/min for all endpoints together per user hub. The client stays far below: a token bucket
	 *  (default 30/min, a burst of 5 s worth) and a pause of every Issues call on HTTP 429 that honours Retry-After, doubles on
	 *  consecutive 429s (cap 10 min, +0-20 % jitter, never shorter than Retry-After) and halves the rate until 20 calls passed. */
	class FRateGate
	{
	public:
		explicit FRateGate(double InPerMinute = 30.0);
		void SetPerMinute(double InPerMinute, double Now);
		/** True when one request may go now (it takes the token). */
		bool TryAcquire(double Now);
		/** Seconds until TryAcquire can pass (0 = now). */
		double WaitSeconds(double Now);
		/** HTTP 429: pauses every gated call. RetryAfterSec < 0 = absent (30 s). Returns the pause in seconds. */
		double On429(double RetryAfterSec, double Now, double Random01);
		void OnSuccess();
		int32 RequestsLastMinute(double Now);
		double GetPausedUntil() const { return PausedUntil; }
		double GetEffectivePerMinute() const { return PerMinute * SlowFactor; }
		int32 GetTotal429() const { return Total429; }

	private:
		double Capacity() const;
		void Refill(double Now);
		double PerMinute = 30.0, Tokens = 0.0, LastRefill = -1.0, PausedUntil = 0.0, SlowFactor = 1.0;
		int32 Consecutive429 = 0, Total429 = 0, SuccessesSinceSlow = 0;
		TArray<double> Stamps;
	};

	// --- placement config (ProjectLibrary/acc-issues.json, schema lecg-acc-issues-config@1) -------------------------------------
	struct FPlaceFile
	{
		FString File, LineageUrn;
		FVector OriginFt = FVector::ZeroVector;    // the Revit internal point (ft) at the UE origin for this file's import
		int32 AccuracyCm = 0;
	};
	struct FPlaceModel
	{
		FString Key, ViewerProject, Level, ModelSetId, ModelSetName;
		TArray<FPlaceFile> Files;
	};
	struct FConfig
	{
		FString ProjectId, ProjectName, HubId, Status = TEXT("derived");
		TArray<FPlaceModel> Models;
		bool Parse(const FString& Json, FString& OutError);
		/** A lineage URN (a trailing "@<version>" is ignored) -> its file, and the model holding it. */
		const FPlaceFile* FindFile(const FString& Urn, const FPlaceModel** OutModel = nullptr) const;
		/** The model whose viewer level has this short name ("L_<PROJECT>"). */
		const FPlaceModel* ModelForLevel(const FString& LevelShortName) const;
		/** Every file's lineage URN, comma-separated: the issues filter (pins on these models only). */
		FString AllLineages() const;
	};
	/** Where acc-issues.json and acc-elements/ live: <build>/acc packaged (build_viewer.copy_acc), else <project>/ProjectLibrary. */
	FString DataDir(const FString& BuildRoot);
	/** A short key of an Autodesk user id (SHA-256, base64url, 16 characters): names whose cache file it is, never the id itself. */
	FString UserKey(const FString& AutodeskId);

	// --- the element index (phase C: the Hermosillo Dashboard's scripts/acc-element-index.cjs, schema lecg-acc-elements@1) ---------------
	struct FElementRef
	{
		int32 ObjectId = -1;       // the ACC viewer's dbId in that file version (a Model Coordination pushpin's objectId)
		FString ExternalId;        // Revit UniqueId
	};
	/** One ACC file version: the IFC id a Datasmith actor carries (Element*IfcGUID = Revit's stored IfcGUID parameter, which a
	 *  copied element keeps from its source: the pilot's MECH model has 18 actors on one, 2026-11-13) -> the ACC element(s) holding it. One
	 *  element: the pin links to it. Several: copies that no Datasmith data tells apart; the pin goes at the point, unlinked. */
	struct FElementIndex
	{
		FString File, LineageUrn, VersionUrn, ViewableName;
		int32 Version = 0, Count = 0;
		TMap<FString, TArray<FElementRef>> ByActorGuid;
		/** Revit UniqueId -> the element: exact. The Datasmith actors carry it as a tag "Revit.Element.UniqueId.<uid>" (measured
		 *  2026-11-13 on L_<PROJECT>), so a hit needs no IFC id at all when the tag is there. */
		TMap<FString, FElementRef> ByExternalId;
		bool Parse(const FString& Json, FString& OutError);
	};
	/** <data dir>/acc-elements/<lineage id>@v<n>.json for one file (the newest version on disk when several). Empty when none. */
	FString ElementIndexFile(const FString& InDataDir, const FString& LineageUrn);

	/** Model Coordination's issue status for an Issues v1 status ("in_review" -> "InReview"). */
	FString McStatus(const FString& IssuesStatus);
	/** The create body (a JSON array with one issue: an object answers 400, measured 2026-11-11). */
	struct FNewIssueBody
	{
		FString Title, Description, Status = TEXT("open"), TypeId, SubtypeId, AssignedTo, AssignedToType = TEXT("User"), DueDate, Location;
		FString DocumentVersionUrn, ViewableName;
		FVector PinFt = FVector::ZeroVector;      // Revit internal feet, as ACC stores a pushpin (no globalOffset)
		int32 ObjectId = -1;                      // < 0: not linked to one element
		FString ExternalId;
	};
	FString BuildCreateBody(const FNewIssueBody& B);

	// --- the issues state (feedState.ts) --------------------------------------------------------------------------------------
	struct FEntry
	{
		TSharedPtr<FJsonObject> Issue;
		FString IssueText;                 // the issue as compact JSON: an overlap duplicate is skipped
		FString CommentsFor, AttachmentsFor;
		bool bComments = false, bAttachments = false;
		TArray<TSharedPtr<FJsonObject>> Comments, Attachments;
		TMap<FString, FString> Media;      // attachmentId@version -> media file name
		FString SnapshotFor, SnapshotFile;
	};
	struct FDeleted { FString DeletedAt, UpdatedAt, Title; };
	struct FState
	{
		FString ProjectId, ModelUrn, Watermark, DeletedWatermark;
		TMap<FString, FEntry> Issues;
		TMap<FString, FDeleted> Deleted;
		TArray<TSharedPtr<FJsonObject>> IssueTypes, RootCauses, Users, Companies;
		FString ReferenceAt, UsersAt;
		/** The dashboard feed's state.json (lecg-acc-issues-state@1): the equivalence test reads the same state as the feed. */
		bool LoadFeedState(const FString& Json, FString& OutError);
	};
	struct FMerge { TArray<FString> Changed, Removed, NeedComments, NeedAttachments, NeedSnapshot; };
	FString CommentsKey(const TSharedPtr<FJsonObject>& Issue);
	FString AttachmentsKey(const TSharedPtr<FJsonObject>& Issue);
	/** One page of GET issues (bDeletedPass: a filter[deleted]=true page). Overlap duplicates (same JSON) are ignored. */
	FMerge MergeIssuePage(FState& S, const TArray<TSharedPtr<FJsonValue>>& Results, bool bDeletedPass);
	/** What the state still needs (after a restart from the cache the queues are empty). */
	FMerge PendingWork(const FState& S);
	/** Full reconcile: drops issues no longer listed (unlinked, moved, permission lost). */
	TArray<FString> ReconcileIssueIds(FState& S, const TSet<FString>& Listed);
	void SetComments(FState& S, const FString& IssueId, const TArray<TSharedPtr<FJsonValue>>& Items);
	void SetAttachments(FState& S, const FString& IssueId, const TArray<TSharedPtr<FJsonValue>>& Items);

	struct FHealth
	{
		FString State = TEXT("starting");  // starting | live | stale | rate_limited | reconnect_required | error
		FString LastSuccessAt, LastError, PausedUntil;
		int32 RequestsLastMinute = 0;
	};
	/** feedState.ts buildSnapshot: the lean snapshot the view reads, every pin placed in UE cm through acc-issues.json. One
	 *  deliberate difference: a person without a name is never shown (nor written) by email. */
	TSharedRef<FJsonObject> BuildSnapshot(const FState& S, const FHealth& Health, const FString& GeneratedAt, const FConfig* Place);
	/** The snapshot without generatedAt and health: its hash moves only when the data does. */
	uint32 SnapshotDataHash(const TSharedRef<FJsonObject>& Snapshot);
}

/**
 * One ACC project for the signed-in user. Game thread only (FHttpModule callbacks arrive there). One request at a time; a user
 * action (Send with bUrgent) goes before the background sync. Ticked by UCelestialToolsSubsystem::TickSignIn while signed in.
 */
class FCelestialAccClient
{
public:
	struct FResponse
	{
		int32 Status = 0;          // HTTP status; 0 = no answer (network); -1 = signed out (no token); -2 = refused (not Autodesk)
		FString Text;              // the body (JSON calls); never logged
		TArray<uint8> Bytes;       // the body (binary downloads)
		FString Location;          // a Location header (none used yet)
		bool IsOk() const { return Status >= 200 && Status < 300; }
	};
	/** Shared by a caller and its request: bWithdrawn before it goes out drops it unsent, with no answer; bSent = it went out
	 *  and was not refused before it ran (a 429 or 401 puts it back unsent). A create past its deadline uses it. */
	struct FTicket
	{
		bool bSent = false;
		bool bWithdrawn = false;
	};
	struct FRequest
	{
		FString Verb = TEXT("GET"), Url, ContentType;
		TArray<uint8> Body;
		bool bGated = false;       // ACC Issues v1: the shared 500/min budget (FRateGate)
		bool bBearer = true;       // false: a signed URL (S3 / CDN), sent with no Authorization header
		bool bBinary = false;      // keep the body as bytes
		float TimeoutSec = 30.f;
		TFunction<void(const FResponse&)> Done;
		TSharedPtr<FTicket> Ticket;      // optional
		// engine state
		int32 Attempt = 0, ServerErrors = 0;
		bool bRefreshed = false, bUrgent = false;
	};
	struct FDeps
	{
		/** FCelestialAutodeskSession::WithAccessToken: an empty token = signed out or the refresh was refused. */
		TFunction<void(TFunction<void(const FString&)>)> WithToken;
		/** A 401: the next WithToken refreshes first. */
		TFunction<void()> TokenRejected;
		/** <cache root>/<project>: issues-<user key>.json and media/ (empty = no disk cache). */
		FString CacheDir;
		/** The session was not remembered (lecg.Autodesk.Remember 0): the cache goes when the client does. */
		bool bPurgeOnExit = false;
	};

	FCelestialAccClient(const CelestialAcc::FConfig& InConfig, FDeps InDeps);
	~FCelestialAccClient();

	/** Every frame. bViewerActive: the Issues mode is open (a sync every 10 s, else every 5 min). */
	void Tick(double Now, bool bViewerActive);
	/** The viewer opened this issue: its comments and attachments go first in the next sync, which starts at once. */
	void Prioritize(const FString& IssueId);
	void SyncNow() { NextCycleAt = 0.0; }
	/** Queues a request (urgent: before the background sync). The bearer token is added here, for developer.api.autodesk.com only. */
	void Send(FRequest Request, bool bUrgent);

	const FString& GetSnapshotJson() const { return SnapshotJson; }
	uint32 GetSnapshotSerial() const { return SnapshotSerial; }
	CelestialAcc::FHealth GetHealth(double Now);
	const CelestialAcc::FState& GetState() const { return State; }
	const CelestialAcc::FConfig& GetConfig() const { return Config; }
	FString GetMediaDir() const;
	bool IsSyncing() const { return bInCycle; }
	/** users/me of the Issues API (permittedStatuses, permissionLevels ...): null until the first reference sync. */
	TSharedPtr<FJsonObject> GetMe() const { return Me; }
	/** Display name of an ACC person or company id ("" when unknown). */
	FString NameOf(const FString& Id) const;
	/** Deletes the on-disk cache (sign-out: the next person on this Windows account sees none of it). */
	void PurgeCache();
	/** Whose data this is: a key of the signed-in user's Autodesk id (CelestialAcc::UserKey). The snapshot cache is read and written
	 *  only under it, so a second person on this Windows account never sees the first one's issues, not even before a sync. */
	const FString& GetOwnerKey() const { return OwnerKey; }
	void SetOwnerKey(const FString& Key);
	/** Requests per minute actually sent (all hosts) and gated (Issues), for the log line and the budget proof. */
	int32 GetSentLastMinute(double Now);

private:
	// the background sync, one cycle at a time (feedLoop.ts tick): reference, people, delta, deleted, reconcile, details, snapshots
	void StartCycle(double Now);
	void RunStep(int32 Index);
	void EndCycle(bool bOk, const FString& Error);
	void StepReference(TFunction<void()> Next);
	void StepPeople(TFunction<void()> Next);
	void StepIssues(bool bDeletedPass, const FString& Since, bool bReconcile, TFunction<void()> Next);
	void StepDetails(TFunction<void()> Next);
	void StepSnapshots(TFunction<void()> Next);
	void SyncMedia(const FString& IssueId, TFunction<void()> Next);
	void DownloadOss(const FString& StorageUrn, const FString& File, TFunction<void(bool)> Done);
	/** Every page of an offset-paginated list (`results` + `pagination`). Status 200 with the items, or the first failure. */
	void GetAllPages(TFunction<FString(int32 Offset, int32 Limit)> BuildUrl, bool bGated, int32 Limit,
		TFunction<void(int32 Status, TArray<TSharedPtr<FJsonValue>>& Items)> Done);
	void Publish();
	void LoadCache();
	FString CacheFile() const;

	// the request engine
	void Pump(double Now);
	void Dispatch(FRequest Request, const FString& Token);
	void Finish(FRequest Request, int32 Status, FString Text, TArray<uint8> Bytes, const FString& RetryAfter);

	CelestialAcc::FConfig Config;
	FDeps Deps;
	CelestialAcc::FState State;
	CelestialAcc::FRateGate Gate;
	TSharedPtr<FJsonObject> Me;
	TMap<FString, FString> Names;        // person / company id -> name (memory only)

	// cycle
	bool bInCycle = false, bFirstSync = false, bViewerActive = false;
	double NextCycleAt = 0.0, LastReferenceAt = -1e9, LastUsersAt = -1e9, LastDeletedAt = -1e9, LastReconcileAt = -1e9;
	double LastSuccessAt = -1.0, LastTickInterval = 10.0;
	FDateTime LastSuccessUtc;
	FString LastError;
	bool bAuthBroken = false;
	TArray<TFunction<void(TFunction<void()>)>> Steps;
	int32 StepIndex = 0;
	FString CycleError;
	TArray<FString> Priority;
	TSet<FString> PendingComments, PendingAttachments, PendingSnapshots;

	// snapshot
	FString SnapshotJson;
	uint32 SnapshotSerial = 0, SnapshotHash = 0;
	FString OwnerKey;
	bool bCacheTried = false;
	int32 Rejected401 = 0;               // refreshes a 401 caused since the last answered call: ACC refusing every token stops at 2

	// engine
	TArray<FRequest> Urgent, Background;
	bool bBusy = false;                  // one request in flight (or waiting for its token)
	double RetryAt = 0.0;                // 5xx / network backoff of the head request
	double LastMinuteLogAt = -1.0;
	TArray<double> SentStamps;
	TSharedPtr<bool> Alive = MakeShared<bool>(true);
};
