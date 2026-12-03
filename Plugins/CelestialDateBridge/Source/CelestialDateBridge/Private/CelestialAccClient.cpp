// The viewer's own ACC client (phase B, the viewer's design spec):
// a port of the dashboard's issues feed (the Hermosillo Dashboard's lib/acc/issuesFeed/{rateGate,apsGet,feedState,feedLoop,placement}.ts)
// that runs on the signed-in user's token. Same request policy (one at a time, a 30/min token bucket for ACC Issues, 429 pause
// with Retry-After, 5xx backoff, one refresh on 401), same delta / deleted / reconcile cadence, same snapshot.
#include "CelestialAccClient.h"
#include "CelestialAutodeskAuth.h"

#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "HttpModule.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "Misc/Crc.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

#include <limits>

DEFINE_LOG_CATEGORY_STATIC(LogCelestialAcc, Log, All);

namespace CelestialAccImpl
{
	const TCHAR* const ApiBase = TEXT("https://developer.api.autodesk.com");
	constexpr double CmPerFt = 30.48;
	constexpr double PerspectiveFov = 50.0;
	constexpr int32 MediaMaxBytes = 15 * 1024 * 1024;
	constexpr double FastPollSec = 10.0, SlowPollSec = 300.0, DeletedEverySec = 60.0, ReconcileEverySec = 1800.0;
	constexpr double ReferenceEverySec = 3600.0, UsersEverySec = 6.0 * 3600.0;
	constexpr double GatePerMinute = 30.0, GateInitialPerMinute = 120.0;
	constexpr int32 DetailPerTick = 10, SnapshotsPerTick = 5, MaxAttempts = 6;
	// one counter for every client in the process: a new client (sign out, sign in) never repeats an old snapshot's serial
	uint32 GSnapshotSerials = 0;
	const TCHAR* const IfcChars = TEXT("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_$");

	TSharedPtr<FJsonObject> ParseObject(const FString& Text)
	{
		TSharedPtr<FJsonObject> O;
		if (Text.IsEmpty() || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), O)) return nullptr;
		return O;
	}

	FString JStr(const TSharedPtr<FJsonObject>& O, const TCHAR* Key)
	{
		FString S;
		return O.IsValid() && O->TryGetStringField(Key, S) ? S : FString();
	}

	/** feedState.ts num(): a JSON number only. */
	bool JNum(const TSharedPtr<FJsonObject>& O, const TCHAR* Key, double& Out)
	{
		const TSharedPtr<FJsonValue> V = O.IsValid() ? O->TryGetField(Key) : nullptr;
		if (!V.IsValid() || V->Type != EJson::Number) return false;
		Out = V->AsNumber();
		return FMath::IsFinite(Out);
	}

	/** feedState.ts count(): a number or a numeric string, else 0. */
	double JCount(const TSharedPtr<FJsonObject>& O, const TCHAR* Key)
	{
		const TSharedPtr<FJsonValue> V = O.IsValid() ? O->TryGetField(Key) : nullptr;
		if (!V.IsValid()) return 0.0;
		if (V->Type == EJson::Number) return FMath::IsFinite(V->AsNumber()) ? V->AsNumber() : 0.0;
		if (V->Type == EJson::String)
		{
			const FString S = V->AsString().TrimStartAndEnd();
			if (S.IsEmpty()) return 0.0;
			return S.IsNumeric() ? FCString::Atod(*S) : 0.0;
		}
		if (V->Type == EJson::Boolean) return V->AsBool() ? 1.0 : 0.0;
		return 0.0;
	}

	bool JIsBool(const TSharedPtr<FJsonObject>& O, const TCHAR* Key, bool& Out)
	{
		const TSharedPtr<FJsonValue> V = O.IsValid() ? O->TryGetField(Key) : nullptr;
		if (!V.IsValid() || V->Type != EJson::Boolean) return false;
		Out = V->AsBool();
		return true;
	}

	TSharedPtr<FJsonObject> JObj(const TSharedPtr<FJsonObject>& O, const TCHAR* Key)
	{
		const TSharedPtr<FJsonObject>* Out = nullptr;
		return O.IsValid() && O->TryGetObjectField(Key, Out) && Out ? *Out : nullptr;
	}

	const TArray<TSharedPtr<FJsonValue>>& JArr(const TSharedPtr<FJsonObject>& O, const TCHAR* Key)
	{
		static const TArray<TSharedPtr<FJsonValue>> Empty;
		const TArray<TSharedPtr<FJsonValue>>* Out = nullptr;
		return O.IsValid() && O->TryGetArrayField(Key, Out) && Out ? *Out : Empty;
	}
	// the array lives inside the object: a temporary one would be freed under the caller (see IC::ArrField, 2026-11-13 crash)
	const TArray<TSharedPtr<FJsonValue>>& JArr(TSharedPtr<FJsonObject>&& O, const TCHAR* Key) = delete;

	bool JIsArray(const TSharedPtr<FJsonObject>& O, const TCHAR* Key)
	{
		const TSharedPtr<FJsonValue> V = O.IsValid() ? O->TryGetField(Key) : nullptr;
		return V.IsValid() && V->Type == EJson::Array;
	}

	TSharedPtr<FJsonValue> Null() { return MakeShared<FJsonValueNull>(); }
	TSharedPtr<FJsonValue> StrOrNull(const FString& S) { return S.IsEmpty() ? Null() : TSharedPtr<FJsonValue>(MakeShared<FJsonValueString>(S)); }
	TSharedPtr<FJsonValue> Num(double D) { return MakeShared<FJsonValueNumber>(D); }

	/** `x ?? null` on a raw field: the value as ACC gave it (an empty string stays), or null. */
	TSharedPtr<FJsonValue> RawOrNull(const TSharedPtr<FJsonObject>& O, const TCHAR* Key)
	{
		const TSharedPtr<FJsonValue> V = O.IsValid() ? O->TryGetField(Key) : nullptr;
		return V.IsValid() && V->Type != EJson::Null && V->Type != EJson::None ? V : Null();
	}

	/** JavaScript's String(number) for the keys the feed writes ("3", "2.5"). */
	FString JsNumber(double D)
	{
		if (FMath::IsNearlyEqual(D, FMath::RoundToDouble(D)) && FMath::Abs(D) < 9e15) return FString::Printf(TEXT("%lld"), int64(FMath::RoundToDouble(D)));
		return FString::Printf(TEXT("%.17g"), D);
	}

	TArray<TSharedPtr<FJsonValue>> VecJson(const FVector& V)
	{
		return { Num(V.X), Num(V.Y), Num(V.Z) };
	}

	/** placement.ts vec(): [x, y, z] (numbers or numeric strings) or {x, y, z?}. */
	bool VecOf(const TSharedPtr<FJsonValue>& V, FVector& Out)
	{
		if (!V.IsValid()) return false;
		auto ToD = [](const TSharedPtr<FJsonValue>& E, double& D) -> bool
		{
			if (!E.IsValid()) return false;
			if (E->Type == EJson::Number) D = E->AsNumber();
			else if (E->Type == EJson::String) { const FString S = E->AsString().TrimStartAndEnd(); if (S.IsEmpty() || !S.IsNumeric()) return false; D = FCString::Atod(*S); }
			else if (E->Type == EJson::Null) D = 0.0;     // Number(null) = 0
			else return false;
			return FMath::IsFinite(D);
		};
		double X = 0, Y = 0, Z = 0;
		if (V->Type == EJson::Array)
		{
			const TArray<TSharedPtr<FJsonValue>>& A = V->AsArray();
			if (A.Num() < 3 || !ToD(A[0], X) || !ToD(A[1], Y) || !ToD(A[2], Z)) return false;
		}
		else if (V->Type == EJson::Object)
		{
			const TSharedPtr<FJsonObject> O = V->AsObject();
			if (!O.IsValid() || !ToD(O->TryGetField(TEXT("x")), X) || !ToD(O->TryGetField(TEXT("y")), Y)) return false;
			const TSharedPtr<FJsonValue> ZV = O->TryGetField(TEXT("z"));
			if (ZV.IsValid() && !ToD(ZV, Z)) return false;     // {x, y} alone: z = 0 (o.z ?? 0)
		}
		else return false;
		Out = FVector(X, Y, Z);
		return true;
	}

	/** Number(v) for a viewport field: NaN when absent or not numeric. */
	double NumberOrNaN(const TSharedPtr<FJsonObject>& O, const TCHAR* Key)
	{
		const TSharedPtr<FJsonValue> V = O.IsValid() ? O->TryGetField(Key) : nullptr;
		if (!V.IsValid()) return std::numeric_limits<double>::quiet_NaN();
		if (V->Type == EJson::Number) return V->AsNumber();
		if (V->Type == EJson::String) { const FString S = V->AsString().TrimStartAndEnd(); return S.IsEmpty() ? 0.0 : S.IsNumeric() ? FCString::Atod(*S) : std::numeric_limits<double>::quiet_NaN(); }
		if (V->Type == EJson::Null) return 0.0;
		if (V->Type == EJson::Boolean) return V->AsBool() ? 1.0 : 0.0;
		return std::numeric_limits<double>::quiet_NaN();
	}

	FString PathOf(const FString& Url)
	{
		FString P = Url;
		int32 Q = INDEX_NONE;
		if (P.FindChar(TEXT('?'), Q)) P.LeftInline(Q);
		P.RemoveFromStart(ApiBase);
		return P;
	}

	FString HostOf(const FString& Url)
	{
		FString Rest = Url;
		const int32 S = Rest.Find(TEXT("://"));
		if (S == INDEX_NONE) return FString();
		Rest = Rest.Mid(S + 3);
		int32 End = Rest.Len();
		for (const TCHAR C : { TEXT('/'), TEXT('?'), TEXT('#') }) { int32 I = INDEX_NONE; if (Rest.FindChar(C, I)) End = FMath::Min(End, I); }
		FString Host = Rest.Left(End).ToLower();
		int32 Colon = INDEX_NONE;
		if (Host.FindLastChar(TEXT(':'), Colon)) Host.LeftInline(Colon);
		return Host;
	}

	/** The only host the bearer token is ever sent to. */
	bool IsApsApi(const FString& Url)
	{
		return Url.StartsWith(TEXT("https://developer.api.autodesk.com/"), ESearchCase::IgnoreCase) && !Url.Contains(TEXT("@"));
	}

	FString Enc(const FString& S) { return CelestialAutodeskAuth::UrlEncode(S); }

	FString SanitizeFileStem(const FString& S)
	{
		FString Out;
		for (const TCHAR C : S) if (FChar::IsAlnum(C) || C == TEXT('-')) Out.AppendChar(C);
		return Out;
	}

	FString LowerAlnum(const FString& S)
	{
		FString Out;
		for (const TCHAR C : S.ToLower()) if ((C >= TEXT('a') && C <= TEXT('z')) || (C >= TEXT('0') && C <= TEXT('9'))) Out.AppendChar(C);
		return Out;
	}

	bool ParseIso(const FString& Iso, FDateTime& Out)
	{
		return !Iso.IsEmpty() && FDateTime::ParseIso8601(*Iso, Out);
	}
}

namespace CelestialAcc
{
	using namespace CelestialAccImpl;

	// --- pure helpers -----------------------------------------------------------------------------------------------------

	FString UniqueIdToIfcGuid(const FString& UniqueId)
	{
		// "<8>-<4>-<4>-<4>-<12>-<8>": the episode GUID as written, then the element id in hex
		if (UniqueId.Len() != 45) return FString();
		static const int32 Dashes[] = { 8, 13, 18, 23, 36 };
		for (int32 i = 0; i < UniqueId.Len(); ++i)
		{
			const bool bDash = i == Dashes[0] || i == Dashes[1] || i == Dashes[2] || i == Dashes[3] || i == Dashes[4];
			if (bDash ? UniqueId[i] != TEXT('-') : !FChar::IsHexDigit(UniqueId[i])) return FString();
		}
		FString Hex = UniqueId.Left(36).Replace(TEXT("-"), TEXT(""));      // 32 hex digits
		uint8 B[16];
		for (int32 i = 0; i < 16; ++i) B[i] = uint8(FParse::HexDigit(Hex[2 * i]) * 16 + FParse::HexDigit(Hex[2 * i + 1]));
		uint32 Element = 0;
		for (int32 i = 37; i < 45; ++i) Element = Element * 16 + uint32(FParse::HexDigit(UniqueId[i]));
		uint32 Last = (uint32(B[12]) << 24) | (uint32(B[13]) << 16) | (uint32(B[14]) << 8) | uint32(B[15]);
		Last ^= Element;
		B[12] = uint8(Last >> 24); B[13] = uint8(Last >> 16); B[14] = uint8(Last >> 8); B[15] = uint8(Last);
		uint64 Hi = 0, Lo = 0;
		for (int32 i = 0; i < 8; ++i) { Hi = (Hi << 8) | B[i]; Lo = (Lo << 8) | B[8 + i]; }
		TCHAR Out[23];
		Out[22] = 0;
		for (int32 i = 21; i >= 1; --i)
		{
			Out[i] = IfcChars[Lo & 63];
			Lo = (Lo >> 6) | (Hi << 58);
			Hi >>= 6;
		}
		Out[0] = IfcChars[Lo & 3];
		return FString(Out);
	}

	FVector InternalFtToUe(const FVector& P, const FVector& O)
	{
		return FVector((P.X - O.X) * CmPerFt, -(P.Y - O.Y) * CmPerFt, (P.Z - O.Z) * CmPerFt);
	}

	FVector UeToInternalFt(const FVector& P, const FVector& O)
	{
		return FVector(P.X / CmPerFt + O.X, -P.Y / CmPerFt + O.Y, P.Z / CmPerFt + O.Z);
	}

	FVector InternalDirToUe(const FVector& D) { return FVector(D.X, -D.Y, D.Z); }

	FFramed FrameOnPin(const FVector& Eye, const FVector& Target, const FVector& Up, const FVector& Pin, bool bOrtho, double OrthoHeightCm,
		double FovDeg, double Aspect)
	{
		auto Norm = [](const FVector& A) { const double L = A.Size(); return L > 0.0 ? A / L : A; };
		const FVector Fw = Norm(Target - Eye);
		const FVector Rt = Norm(FVector::CrossProduct(Fw, Up));
		const FVector Uu = FVector::CrossProduct(Rt, Fw);
		const FVector D = Pin - Eye;
		const double Depth = FVector::DotProduct(D, Fw);
		const double Asp = FMath::IsFinite(Aspect) && Aspect > 0.2 ? Aspect : 16.0 / 9.0;
		const double Fov = FMath::IsFinite(FovDeg) && FovDeg > 1.0 ? FovDeg : PerspectiveFov;
		FFramed Out;
		if (!bOrtho && Depth > 0.0)
		{
			const double HalfH = Depth * FMath::Tan(Fov * UE_DOUBLE_PI / 360.0);
			if (FMath::Abs(FVector::DotProduct(D, Uu)) <= 0.9 * HalfH && FMath::Abs(FVector::DotProduct(D, Rt)) <= 0.9 * HalfH * Asp)
			{
				Out.Eye = Eye; Out.Target = Target; Out.Up = Up; Out.FovDeg = Fov; Out.bAccMode = true;
				return Out;
			}
		}
		const double WantHalfH = bOrtho && FMath::IsFinite(OrthoHeightCm) && OrthoHeightCm > 0.0 ? OrthoHeightCm / 2.0
			: FMath::Max(Depth, 800.0) * FMath::Tan(Fov * UE_DOUBLE_PI / 360.0);
		const double Lens = bOrtho ? PerspectiveFov : Fov;
		const double Dist = FMath::Min(15000.0, FMath::Max(800.0, WantHalfH / FMath::Tan(Lens * UE_DOUBLE_PI / 360.0)));
		Out.Eye = Pin - Fw * Dist;
		Out.Target = Pin;
		Out.Up = FVector(0, 0, 1);
		Out.FovDeg = Lens;
		Out.bAccMode = false;
		return Out;
	}

	double ParseRetryAfter(const FString& Value, const FDateTime& NowUtc)
	{
		const FString T = Value.TrimStartAndEnd();
		if (T.IsEmpty()) return -1.0;
		if (T.IsNumeric()) return FCString::Atod(*T);
		FDateTime At;
		if (FDateTime::ParseHttpDate(T, At)) return FMath::Max(0.0, FMath::CeilToDouble((At - NowUtc).GetTotalSeconds()));
		return -1.0;
	}

	FString IsoUtc(const FDateTime& T)
	{
		return FString::Printf(TEXT("%04d-%02d-%02dT%02d:%02d:%02d.%03dZ"), T.GetYear(), T.GetMonth(), T.GetDay(), T.GetHour(), T.GetMinute(),
			T.GetSecond(), T.GetMillisecond());
	}

	FString MaxIso(const FString& A, const FString& B)
	{
		if (B.IsEmpty()) return A;
		if (A.IsEmpty()) return B;
		FDateTime TA, TB;
		const bool bA = ParseIso(A, TA), bB = ParseIso(B, TB);
		if (!bB) return A;          // Date.parse(b) NaN: NaN > x is false
		if (!bA) return A;          // x > NaN is false as well
		// Date.parse is millisecond precision
		return TB.GetTicks() / ETimespan::TicksPerMillisecond > TA.GetTicks() / ETimespan::TicksPerMillisecond ? B : A;
	}

	FString DeltaSince(const FString& Watermark, double OverlapSec)
	{
		FDateTime T;
		if (!ParseIso(Watermark, T)) return FString();
		// Date.parse drops sub-millisecond digits
		const int64 Ms = T.GetTicks() / ETimespan::TicksPerMillisecond;
		return IsoUtc(FDateTime(Ms * ETimespan::TicksPerMillisecond) - FTimespan::FromSeconds(OverlapSec));
	}

	bool ParseStorageUrn(const FString& Urn, FString& OutBucket, FString& OutKey)
	{
		static const FString Prefix = TEXT("urn:adsk.objects:os.object:");
		if (!Urn.StartsWith(Prefix, ESearchCase::CaseSensitive)) return false;
		const FString Rest = Urn.Mid(Prefix.Len());
		int32 Slash = INDEX_NONE;
		if (!Rest.FindChar(TEXT('/'), Slash) || Slash == 0 || Slash >= Rest.Len() - 1) return false;
		OutBucket = Rest.Left(Slash);
		OutKey = Rest.Mid(Slash + 1);
		return true;
	}

	FString SnapshotFileName(const FString& IssueId, const FString& SnapshotUrn)
	{
		// feedState.ts snapshotFileName: <issue>-snap-<12 of the object name>-v1.<ext>
		int32 Dot = INDEX_NONE;
		FString Ext = SnapshotUrn.FindLastChar(TEXT('.'), Dot) ? LowerAlnum(SnapshotUrn.Mid(Dot + 1)) : FString(TEXT("jpg"));
		if (Ext.IsEmpty()) Ext = TEXT("jpg");
		FString Name = SnapshotUrn;
		int32 Slash = INDEX_NONE;
		if (Name.FindLastChar(TEXT('/'), Slash)) Name = Name.Mid(Slash + 1);
		if (Name.FindLastChar(TEXT('.'), Dot)) Name.LeftInline(Dot);
		FString Tag;
		for (const TCHAR C : Name) if (FChar::IsAlnum(C) || C == TEXT('-')) Tag.AppendChar(C);
		Tag.LeftInline(12);
		return SanitizeFileStem(IssueId) + TEXT("-snap") + (Tag.IsEmpty() ? FString() : TEXT("-") + Tag) + TEXT("-v1.") + Ext;
	}

	static FString AttachmentExt(const TSharedPtr<FJsonObject>& A, const TCHAR* Fallback)
	{
		FString Ext = JStr(A, TEXT("fileType"));
		if (Ext.IsEmpty())
		{
			const FString Name = JStr(A, TEXT("fileName"));
			int32 Dot = INDEX_NONE;
			Ext = Name.FindLastChar(TEXT('.'), Dot) ? Name.Mid(Dot + 1) : Name;
		}
		Ext = Ext.ToLower();
		return Ext.IsEmpty() ? FString(Fallback) : Ext;
	}

	FString MediaKey(const TSharedPtr<FJsonObject>& A)
	{
		double V = 1.0;
		return JStr(A, TEXT("attachmentId")) + TEXT("@") + JsNumber(JNum(A, TEXT("version"), V) ? V : 1.0);
	}

	FString MediaFileName(const TSharedPtr<FJsonObject>& A)
	{
		double V = 1.0;
		FString Ext = LowerAlnum(AttachmentExt(A, TEXT("bin")));
		if (Ext.IsEmpty()) Ext = TEXT("bin");
		return SanitizeFileStem(JStr(A, TEXT("attachmentId"))) + TEXT("-v") + JsNumber(JNum(A, TEXT("version"), V) ? V : 1.0) + TEXT(".") + Ext;
	}

	bool IsImageAttachment(const TSharedPtr<FJsonObject>& A)
	{
		const FString Ext = AttachmentExt(A, TEXT(""));
		return Ext == TEXT("jpg") || Ext == TEXT("jpeg") || Ext == TEXT("png");
	}

	FString BuildIssueListUrl(const FString& ProjectId, int32 Limit, int32 Offset, bool bDeleted, const FString& UpdatedSince,
		const FString& LinkedDocumentUrn, const FString& SortBy)
	{
		FString Q = FString::Printf(TEXT("limit=%d&offset=%d&filter%%5Bdeleted%%5D=%s"), Limit, Offset, bDeleted ? TEXT("true") : TEXT("false"));
		if (!UpdatedSince.IsEmpty()) Q += TEXT("&filter%5BupdatedAt%5D=") + Enc(UpdatedSince + TEXT(".."));
		if (!LinkedDocumentUrn.IsEmpty()) Q += TEXT("&filter%5BlinkedDocumentUrn%5D=") + Enc(LinkedDocumentUrn);
		if (!SortBy.IsEmpty()) Q += TEXT("&sortBy=") + Enc(SortBy);
		return FString(ApiBase) + TEXT("/construction/issues/v1/projects/") + Enc(ProjectId) + TEXT("/issues?") + Q;
	}

	FString CompactJson(const TSharedPtr<FJsonObject>& Object)
	{
		FString Out;
		if (!Object.IsValid()) return Out;
		const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> W = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Out);
		FJsonSerializer::Serialize(Object.ToSharedRef(), W);
		return Out;
	}

	FString CompactJson(const TArray<TSharedPtr<FJsonValue>>& Array)
	{
		FString Out;
		const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> W = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Out);
		FJsonSerializer::Serialize(Array, W);
		return Out;
	}

	// --- rate gate ----------------------------------------------------------------------------------------------------------

	FRateGate::FRateGate(double InPerMinute) : PerMinute(FMath::Max(1.0, InPerMinute))
	{
		Tokens = Capacity();
	}

	double FRateGate::Capacity() const
	{
		return FMath::Max(1.0, FMath::FloorToDouble(GetEffectivePerMinute() / 12.0));
	}

	void FRateGate::Refill(double Now)
	{
		if (LastRefill < 0.0) { LastRefill = Now; return; }
		const double Elapsed = FMath::Max(0.0, Now - LastRefill);
		LastRefill = Now;
		Tokens = FMath::Min(Capacity(), Tokens + Elapsed * GetEffectivePerMinute() / 60.0);
	}

	void FRateGate::SetPerMinute(double InPerMinute, double Now)
	{
		Refill(Now);
		PerMinute = FMath::Max(1.0, InPerMinute);
		Tokens = FMath::Min(Tokens, Capacity());
	}

	bool FRateGate::TryAcquire(double Now)
	{
		if (Now < PausedUntil) return false;
		Refill(Now);
		if (Tokens < 1.0) return false;
		Tokens -= 1.0;
		Stamps.Add(Now);
		return true;
	}

	double FRateGate::WaitSeconds(double Now)
	{
		if (Now < PausedUntil) return PausedUntil - Now;
		Refill(Now);
		return Tokens >= 1.0 ? 0.0 : (1.0 - Tokens) * 60.0 / GetEffectivePerMinute();
	}

	double FRateGate::On429(double RetryAfterSec, double Now, double Random01)
	{
		++Consecutive429;
		++Total429;
		const double Base = RetryAfterSec > 0.0 ? RetryAfterSec : 30.0;
		const double Doubled = FMath::Min(600.0, Base * FMath::Pow(2.0, double(Consecutive429 - 1)));
		const double PauseSec = FMath::Max(Base, FMath::Min(600.0, Doubled * (1.0 + 0.2 * FMath::Clamp(Random01, 0.0, 1.0))));
		PausedUntil = Now + PauseSec;
		SlowFactor = 0.5;
		SuccessesSinceSlow = 0;
		Tokens = 0.0;
		return PauseSec;
	}

	void FRateGate::OnSuccess()
	{
		Consecutive429 = 0;
		if (SlowFactor < 1.0 && ++SuccessesSinceSlow >= 20) SlowFactor = 1.0;
	}

	int32 FRateGate::RequestsLastMinute(double Now)
	{
		Stamps.RemoveAll([Now](double S) { return Now - S >= 60.0; });
		return Stamps.Num();
	}

	// --- config ---------------------------------------------------------------------------------------------------------------

	bool FConfig::Parse(const FString& Json, FString& OutError)
	{
		const TSharedPtr<FJsonObject> Root = ParseObject(Json);
		if (!Root.IsValid()) { OutError = TEXT("not JSON"); return false; }
		if (JStr(Root, TEXT("schema")) != TEXT("lecg-acc-issues-config@1")) { OutError = TEXT("schema lecg-acc-issues-config@1 expected"); return false; }
		ProjectId = JStr(Root, TEXT("accProjectId"));
		ProjectId.RemoveFromStart(TEXT("b."));
		ProjectName = JStr(Root, TEXT("accProjectName"));
		HubId = JStr(Root, TEXT("accHubId"));
		const FString St = JStr(Root, TEXT("status"));
		Status = St.IsEmpty() ? FString(TEXT("derived")) : St;
		Models.Reset();
		for (const TSharedPtr<FJsonValue>& MV : JArr(Root, TEXT("models")))
		{
			const TSharedPtr<FJsonObject> M = MV.IsValid() ? MV->AsObject() : nullptr;
			if (!M.IsValid()) continue;
			FPlaceModel& Out = Models.AddDefaulted_GetRef();
			Out.Key = JStr(M, TEXT("key"));
			Out.ViewerProject = JStr(M, TEXT("viewerProject"));
			Out.Level = JStr(M, TEXT("level"));
			const TSharedPtr<FJsonObject> Set = JObj(M, TEXT("modelSet"));
			Out.ModelSetId = JStr(Set, TEXT("id"));
			Out.ModelSetName = JStr(Set, TEXT("name"));
			for (const TSharedPtr<FJsonValue>& FV : JArr(M, TEXT("files")))
			{
				const TSharedPtr<FJsonObject> F = FV.IsValid() ? FV->AsObject() : nullptr;
				if (!F.IsValid()) continue;
				FPlaceFile& File = Out.Files.AddDefaulted_GetRef();
				File.File = JStr(F, TEXT("file"));
				File.LineageUrn = JStr(F, TEXT("lineageUrn"));
				FVector O = FVector::ZeroVector;
				VecOf(F->TryGetField(TEXT("originFt")), O);
				File.OriginFt = O;
				double Acc = 0.0;
				File.AccuracyCm = JNum(F, TEXT("accuracyCm"), Acc) ? int32(Acc) : 0;
			}
		}
		if (ProjectId.IsEmpty()) { OutError = TEXT("accProjectId missing"); return false; }
		return true;
	}

	const FPlaceFile* FConfig::FindFile(const FString& Urn, const FPlaceModel** OutModel) const
	{
		FString Lineage = Urn;
		int32 At = INDEX_NONE;
		if (Lineage.FindLastChar(TEXT('@'), At) && At + 1 < Lineage.Len() && Lineage.Mid(At + 1).IsNumeric()) Lineage.LeftInline(At);
		for (const FPlaceModel& M : Models)
		{
			for (const FPlaceFile& F : M.Files)
			{
				if (F.LineageUrn == Lineage)
				{
					if (OutModel) *OutModel = &M;
					return &F;
				}
			}
		}
		return nullptr;
	}

	const FPlaceModel* FConfig::ModelForLevel(const FString& LevelShortName) const
	{
		for (const FPlaceModel& M : Models) if (FPaths::GetBaseFilename(M.Level) == LevelShortName) return &M;
		return nullptr;
	}

	FString FConfig::AllLineages() const
	{
		TArray<FString> U;
		for (const FPlaceModel& M : Models) for (const FPlaceFile& F : M.Files) U.Add(F.LineageUrn);
		return FString::Join(U, TEXT(","));
	}

	FString UserKey(const FString& AutodeskId)
	{
		if (AutodeskId.IsEmpty()) return FString();
		FTCHARToUTF8 U(*AutodeskId);
		const TArray<uint8> H = CelestialAutodeskAuth::Sha256(TConstArrayView<uint8>(reinterpret_cast<const uint8*>(U.Get()), U.Length()));
		return H.Num() ? CelestialAutodeskAuth::Base64Url(H).Left(16) : FString();
	}

	FString DataDir(const FString& BuildRoot)
	{
		const FString Built = FPaths::Combine(BuildRoot, TEXT("acc"));
		if (FPaths::FileExists(FPaths::Combine(Built, TEXT("acc-issues.json")))) return Built;
		return FPaths::Combine(FPaths::ProjectDir(), TEXT("ProjectLibrary"));
	}

	// --- element index --------------------------------------------------------------------------------------------------------

	bool FElementIndex::Parse(const FString& Json, FString& OutError)
	{
		const TSharedPtr<FJsonObject> Root = ParseObject(Json);
		if (!Root.IsValid() || JStr(Root, TEXT("schema")) != TEXT("lecg-acc-elements@1")) { OutError = TEXT("schema lecg-acc-elements@1 expected"); return false; }
		File = JStr(Root, TEXT("file"));
		LineageUrn = JStr(Root, TEXT("lineageUrn"));
		VersionUrn = JStr(Root, TEXT("versionUrn"));
		ViewableName = JStr(Root, TEXT("viewableName"));
		double V = 0.0;
		Version = JNum(Root, TEXT("version"), V) ? int32(V) : 0;
		ByActorGuid.Reset();
		ByExternalId.Reset();
		Count = 0;
		const TSharedPtr<FJsonObject> Elements = JObj(Root, TEXT("elements"));
		if (!Elements.IsValid()) { OutError = TEXT("no elements"); return false; }
		ByActorGuid.Reserve(Elements->Values.Num());
		for (const TPair<FString, TSharedPtr<FJsonValue>>& P : Elements->Values)
		{
			// [objectId, externalId] or [objectId, externalId, Revit's stored IfcGUID] when it differs from the UniqueId's
			const TArray<TSharedPtr<FJsonValue>>* A = nullptr;
			if (!P.Value.IsValid() || !P.Value->TryGetArray(A) || !A || A->Num() < 2) continue;
			FElementRef R;
			R.ObjectId = int32((*A)[0]->AsNumber());
			R.ExternalId = (*A)[1]->AsString();
			const FString ActorGuid = A->Num() > 2 && (*A)[2].IsValid() && (*A)[2]->Type == EJson::String ? (*A)[2]->AsString() : P.Key;
			ByActorGuid.FindOrAdd(ActorGuid).Add(R);
			ByExternalId.Add(R.ExternalId, R);
			++Count;
		}
		return Count > 0;
	}

	FString ElementIndexFile(const FString& InDataDir, const FString& LineageUrn)
	{
		const int32 Colon = LineageUrn.Find(TEXT("dm.lineage:"));
		const FString Id = Colon == INDEX_NONE ? LineageUrn : LineageUrn.Mid(Colon + 11);
		if (Id.IsEmpty()) return FString();
		const FString Dir = FPaths::Combine(InDataDir, TEXT("acc-elements"));
		TArray<FString> Found;
		IFileManager::Get().FindFiles(Found, *FPaths::Combine(Dir, Id + TEXT("@v*.json")), true, false);
		int32 Best = -1;
		FString BestFile;
		for (const FString& F : Found)
		{
			const FString V = FPaths::GetBaseFilename(F).Mid(Id.Len() + 2);
			if (!V.IsNumeric()) continue;
			const int32 N = FCString::Atoi(*V);
			if (N > Best) { Best = N; BestFile = FPaths::Combine(Dir, F); }
		}
		return BestFile;
	}

	FString McStatus(const FString& S)
	{
		static const TPair<const TCHAR*, const TCHAR*> Map[] = { { TEXT("draft"), TEXT("Draft") }, { TEXT("open"), TEXT("Open") }, { TEXT("pending"), TEXT("Pending") },
			{ TEXT("in_progress"), TEXT("InProgress") }, { TEXT("completed"), TEXT("Completed") }, { TEXT("in_review"), TEXT("InReview") },
			{ TEXT("not_approved"), TEXT("NotApproved") }, { TEXT("in_dispute"), TEXT("InDispute") }, { TEXT("closed"), TEXT("Closed") } };
		for (const auto& P : Map) if (S == P.Key) return P.Value;
		return TEXT("Open");
	}

	FString BuildCreateBody(const FNewIssueBody& B)
	{
		// Model Coordination POST modelsets/{id}/issues (proven on a live issue): a pushpin in Revit internal feet on one
		// file version and its view; the body is an ARRAY of issues
		const TSharedRef<FJsonObject> I = MakeShared<FJsonObject>();
		I->SetStringField(TEXT("title"), B.Title);
		if (!B.Description.IsEmpty()) I->SetStringField(TEXT("description"), B.Description);
		I->SetStringField(TEXT("status"), McStatus(B.Status));
		I->SetStringField(TEXT("issueTypeId"), B.TypeId);
		I->SetStringField(TEXT("issueSubTypeId"), B.SubtypeId);
		if (!B.AssignedTo.IsEmpty())
		{
			I->SetStringField(TEXT("assignedTo"), B.AssignedTo);
			I->SetStringField(TEXT("assignedToType"), B.AssignedToType);
		}
		if (!B.DueDate.IsEmpty()) I->SetStringField(TEXT("dueDate"), B.DueDate);
		if (!B.Location.IsEmpty()) I->SetStringField(TEXT("locationDescription"), B.Location);
		I->SetStringField(TEXT("documentVersionUrn"), B.DocumentVersionUrn);
		I->SetStringField(TEXT("viewableName"), B.ViewableName);
		const TSharedRef<FJsonObject> Ctx = MakeShared<FJsonObject>();
		Ctx->SetStringField(TEXT("urn"), B.DocumentVersionUrn);
		Ctx->SetStringField(TEXT("viewableName"), B.ViewableName);
		I->SetArrayField(TEXT("viewContext"), { MakeShared<FJsonValueObject>(Ctx) });
		const TSharedRef<FJsonObject> Pin = MakeShared<FJsonObject>();
		Pin->SetStringField(TEXT("type"), TEXT("TwoDVectorPushpin"));
		const TSharedRef<FJsonObject> Loc = MakeShared<FJsonObject>();
		Loc->SetNumberField(TEXT("x"), B.PinFt.X);
		Loc->SetNumberField(TEXT("y"), B.PinFt.Y);
		Loc->SetNumberField(TEXT("z"), B.PinFt.Z);
		Pin->SetObjectField(TEXT("location"), Loc);
		if (B.ObjectId >= 0) Pin->SetNumberField(TEXT("objectId"), B.ObjectId);
		if (!B.ExternalId.IsEmpty()) Pin->SetStringField(TEXT("externalId"), B.ExternalId);
		I->SetObjectField(TEXT("pushpin"), Pin);
		return CompactJson(TArray<TSharedPtr<FJsonValue>>{ MakeShared<FJsonValueObject>(I) });
	}

	// --- state ----------------------------------------------------------------------------------------------------------------

	FString CommentsKey(const TSharedPtr<FJsonObject>& Issue)
	{
		return JStr(Issue, TEXT("updatedAt")) + TEXT("|") + JsNumber(JCount(Issue, TEXT("commentCount")));
	}

	FString AttachmentsKey(const TSharedPtr<FJsonObject>& Issue)
	{
		return JStr(Issue, TEXT("updatedAt")) + TEXT("|") + JsNumber(JCount(Issue, TEXT("attachmentCount")));
	}

	FMerge MergeIssuePage(FState& S, const TArray<TSharedPtr<FJsonValue>>& Results, bool bDeletedPass)
	{
		FMerge Out;
		for (const TSharedPtr<FJsonValue>& V : Results)
		{
			const TSharedPtr<FJsonObject> Issue = V.IsValid() ? V->AsObject() : nullptr;
			const FString Id = JStr(Issue, TEXT("id"));
			if (Id.IsEmpty()) continue;
			const FString UpdatedAt = JStr(Issue, TEXT("updatedAt"));
			if (bDeletedPass)
			{
				S.DeletedWatermark = MaxIso(S.DeletedWatermark, !UpdatedAt.IsEmpty() ? UpdatedAt : JStr(Issue, TEXT("deletedAt")));
				const FDeleted* Prev = S.Deleted.Find(Id);
				if (!Prev || Prev->UpdatedAt != UpdatedAt)
				{
					FDeleted D;
					D.DeletedAt = JStr(Issue, TEXT("deletedAt"));
					D.UpdatedAt = UpdatedAt;
					D.Title = JStr(Issue, TEXT("title"));
					S.Deleted.Add(Id, D);
				}
				if (S.Issues.Remove(Id) > 0) Out.Removed.Add(Id);
				continue;
			}
			S.Watermark = MaxIso(S.Watermark, UpdatedAt);
			const FString Text = CompactJson(Issue);
			FEntry* Prev = S.Issues.Find(Id);
			if (Prev && JStr(Prev->Issue, TEXT("updatedAt")) == UpdatedAt && Prev->IssueText == Text) continue;     // overlap duplicate
			S.Deleted.Remove(Id);       // restored
			FEntry& E = Prev ? *Prev : S.Issues.Add(Id);
			E.Issue = Issue;
			E.IssueText = Text;
			Out.Changed.Add(Id);
			if (E.CommentsFor != CommentsKey(Issue) && (JCount(Issue, TEXT("commentCount")) > 0 || E.Comments.Num() > 0)) Out.NeedComments.Add(Id);
			if (E.AttachmentsFor != AttachmentsKey(Issue) && (JCount(Issue, TEXT("attachmentCount")) > 0 || E.Attachments.Num() > 0)) Out.NeedAttachments.Add(Id);
			const FString Snap = JStr(Issue, TEXT("snapshotUrn"));
			if (!Snap.IsEmpty() && E.SnapshotFor != Snap) Out.NeedSnapshot.Add(Id);
		}
		return Out;
	}

	FMerge PendingWork(const FState& S)
	{
		FMerge Out;
		for (const TPair<FString, FEntry>& P : S.Issues)
		{
			const FEntry& E = P.Value;
			if (E.CommentsFor != CommentsKey(E.Issue) && (JCount(E.Issue, TEXT("commentCount")) > 0 || E.Comments.Num() > 0)) Out.NeedComments.Add(P.Key);
			if (E.AttachmentsFor != AttachmentsKey(E.Issue) && (JCount(E.Issue, TEXT("attachmentCount")) > 0 || E.Attachments.Num() > 0)) Out.NeedAttachments.Add(P.Key);
			const FString Snap = JStr(E.Issue, TEXT("snapshotUrn"));
			if (!Snap.IsEmpty() && E.SnapshotFor != Snap) Out.NeedSnapshot.Add(P.Key);
		}
		return Out;
	}

	TArray<FString> ReconcileIssueIds(FState& S, const TSet<FString>& Listed)
	{
		TArray<FString> Removed;
		for (const TPair<FString, FEntry>& P : S.Issues) if (!Listed.Contains(P.Key)) Removed.Add(P.Key);
		for (const FString& Id : Removed) S.Issues.Remove(Id);
		return Removed;
	}

	void SetComments(FState& S, const FString& IssueId, const TArray<TSharedPtr<FJsonValue>>& Items)
	{
		FEntry* E = S.Issues.Find(IssueId);
		if (!E) return;
		E->Comments.Reset();
		for (const TSharedPtr<FJsonValue>& V : Items)
		{
			const TSharedPtr<FJsonObject> C = V.IsValid() ? V->AsObject() : nullptr;
			if (C.IsValid() && JStr(C, TEXT("deletedAt")).IsEmpty()) E->Comments.Add(C);
		}
		E->bComments = true;
		E->CommentsFor = CommentsKey(E->Issue);
	}

	void SetAttachments(FState& S, const FString& IssueId, const TArray<TSharedPtr<FJsonValue>>& Items)
	{
		FEntry* E = S.Issues.Find(IssueId);
		if (!E) return;
		E->Attachments.Reset();
		for (const TSharedPtr<FJsonValue>& V : Items)
		{
			const TSharedPtr<FJsonObject> A = V.IsValid() ? V->AsObject() : nullptr;
			bool bDeleted = false;
			if (A.IsValid() && !(JIsBool(A, TEXT("isDeleted"), bDeleted) && bDeleted)) E->Attachments.Add(A);
		}
		E->bAttachments = true;
		E->AttachmentsFor = AttachmentsKey(E->Issue);
	}

	bool FState::LoadFeedState(const FString& Json, FString& OutError)
	{
		const TSharedPtr<FJsonObject> Root = ParseObject(Json);
		if (!Root.IsValid() || JStr(Root, TEXT("schema")) != TEXT("lecg-acc-issues-state@1")) { OutError = TEXT("schema lecg-acc-issues-state@1 expected"); return false; }
		ProjectId = JStr(Root, TEXT("projectId"));
		ModelUrn = JStr(Root, TEXT("modelUrn"));
		Watermark = JStr(Root, TEXT("watermark"));
		DeletedWatermark = JStr(Root, TEXT("deletedWatermark"));
		Issues.Reset();
		if (const TSharedPtr<FJsonObject> Map = JObj(Root, TEXT("issues")))
		{
			for (const TPair<FString, TSharedPtr<FJsonValue>>& P : Map->Values)
			{
				const TSharedPtr<FJsonObject> EO = P.Value.IsValid() ? P.Value->AsObject() : nullptr;
				const TSharedPtr<FJsonObject> Issue = JObj(EO, TEXT("issue"));
				if (!Issue.IsValid()) continue;
				FEntry& E = Issues.Add(P.Key);
				E.Issue = Issue;
				E.IssueText = CompactJson(Issue);
				E.CommentsFor = JStr(EO, TEXT("commentsFor"));
				E.AttachmentsFor = JStr(EO, TEXT("attachmentsFor"));
				E.bComments = JIsArray(EO, TEXT("comments"));
				E.bAttachments = JIsArray(EO, TEXT("attachments"));
				for (const TSharedPtr<FJsonValue>& C : JArr(EO, TEXT("comments"))) if (C.IsValid() && C->AsObject().IsValid()) E.Comments.Add(C->AsObject());
				for (const TSharedPtr<FJsonValue>& A : JArr(EO, TEXT("attachments"))) if (A.IsValid() && A->AsObject().IsValid()) E.Attachments.Add(A->AsObject());
				if (const TSharedPtr<FJsonObject> Media = JObj(EO, TEXT("media"))) for (const TPair<FString, TSharedPtr<FJsonValue>>& M : Media->Values) E.Media.Add(M.Key, M.Value->AsString());
				E.SnapshotFor = JStr(EO, TEXT("snapshotFor"));
				E.SnapshotFile = JStr(EO, TEXT("snapshotFile"));
			}
		}
		Deleted.Reset();
		if (const TSharedPtr<FJsonObject> Map = JObj(Root, TEXT("deleted")))
		{
			for (const TPair<FString, TSharedPtr<FJsonValue>>& P : Map->Values)
			{
				const TSharedPtr<FJsonObject> D = P.Value.IsValid() ? P.Value->AsObject() : nullptr;
				FDeleted Out;
				Out.DeletedAt = JStr(D, TEXT("deletedAt"));
				Out.UpdatedAt = JStr(D, TEXT("updatedAt"));
				Out.Title = JStr(D, TEXT("title"));
				Deleted.Add(P.Key, Out);
			}
		}
		const TSharedPtr<FJsonObject> Ref = JObj(Root, TEXT("reference"));
		auto Objects = [&](const TCHAR* Key, TArray<TSharedPtr<FJsonObject>>& Out)
		{
			Out.Reset();
			for (const TSharedPtr<FJsonValue>& V : JArr(Ref, Key)) if (V.IsValid() && V->AsObject().IsValid()) Out.Add(V->AsObject());
		};
		Objects(TEXT("issueTypes"), IssueTypes);
		Objects(TEXT("rootCauses"), RootCauses);
		Objects(TEXT("users"), Users);
		Objects(TEXT("companies"), Companies);
		ReferenceAt = JStr(Ref, TEXT("fetchedAt"));
		UsersAt = JStr(Ref, TEXT("usersFetchedAt"));
		return true;
	}

	// --- snapshot -------------------------------------------------------------------------------------------------------------

	struct FNames
	{
		TMap<FString, FString> People, Companies, Types, Causes;
		explicit FNames(const FState& S)
		{
			for (const TSharedPtr<FJsonObject>& U : S.Users)
			{
				// name only - the feed falls back to the email; the viewer never shows or writes one
				const FString Name = JStr(U, TEXT("name"));
				if (Name.IsEmpty()) continue;
				const FString A = JStr(U, TEXT("autodeskId")), I = JStr(U, TEXT("id"));
				if (!A.IsEmpty()) People.Add(A, Name);
				if (!I.IsEmpty()) People.Add(I, Name);
			}
			for (const TSharedPtr<FJsonObject>& C : S.Companies)
			{
				const FString Name = JStr(C, TEXT("name"));
				if (Name.IsEmpty()) continue;
				const FString I = JStr(C, TEXT("id")), G = JStr(C, TEXT("memberGroupId"));
				if (!I.IsEmpty()) Companies.Add(I, Name);
				if (!G.IsEmpty()) Companies.Add(G, Name);
			}
			for (const TSharedPtr<FJsonObject>& T : S.IssueTypes)
			{
				const FString Title = JStr(T, TEXT("title"));
				if (!Title.IsEmpty()) Types.Add(JStr(T, TEXT("id")), Title);
				for (const TSharedPtr<FJsonValue>& SV : JArr(T, TEXT("subtypes")))
				{
					const TSharedPtr<FJsonObject> St = SV.IsValid() ? SV->AsObject() : nullptr;
					const FString StTitle = JStr(St, TEXT("title"));
					if (!StTitle.IsEmpty()) Types.Add(JStr(St, TEXT("id")), StTitle);
				}
			}
			for (const TSharedPtr<FJsonObject>& C : S.RootCauses)
			{
				const FString Title = JStr(C, TEXT("title"));
				if (!Title.IsEmpty()) Causes.Add(JStr(C, TEXT("id")), Title);
				for (const TSharedPtr<FJsonValue>& RV : JArr(C, TEXT("rootCauses")))
				{
					const TSharedPtr<FJsonObject> R = RV.IsValid() ? RV->AsObject() : nullptr;
					const FString RTitle = JStr(R, TEXT("title"));
					if (!RTitle.IsEmpty()) Causes.Add(JStr(R, TEXT("id")), RTitle);
				}
			}
		}
	};

	static TSharedPtr<FJsonValue> PlacePin(const TSharedPtr<FJsonObject>& Pin, const TSharedPtr<FJsonValue>& PositionV, const TSharedPtr<FJsonValue>& Viewport,
		const TSharedPtr<FJsonValue>& GlobalOffset, const FConfig* Place)
	{
		const FString Urn = JStr(Pin, TEXT("urn"));
		bool b3D = true;
		const bool bHas3D = JIsBool(Pin, TEXT("is3D"), b3D);
		FVector P;
		if (!Place || Urn.IsEmpty() || (bHas3D && !b3D) || !VecOf(PositionV, P)) return Null();
		const FPlaceModel* Model = nullptr;
		const FPlaceFile* File = Place->FindFile(Urn, &Model);
		if (!File || !Model) return Null();
		FVector G = FVector::ZeroVector;
		if (!VecOf(GlobalOffset, G)) G = FVector::ZeroVector;
		auto ToUe = [&](const FVector& X) { return InternalFtToUe(X + G, File->OriginFt); };
		const FVector Position = ToUe(P);
		TSharedPtr<FJsonValue> Camera = Null();
		const TSharedPtr<FJsonObject> Vp = Viewport.IsValid() && Viewport->Type == EJson::Object ? Viewport->AsObject() : nullptr;
		FVector Eye, Target, Up;
		if (Vp.IsValid() && VecOf(Vp->TryGetField(TEXT("eye")), Eye) && VecOf(Vp->TryGetField(TEXT("target")), Target) && VecOf(Vp->TryGetField(TEXT("up")), Up))
		{
			bool bOrtho = false;
			JIsBool(Vp, TEXT("isOrthographic"), bOrtho);
			const FFramed Fr = FrameOnPin(ToUe(Eye), ToUe(Target), InternalDirToUe(Up), Position, bOrtho, NumberOrNaN(Vp, TEXT("orthographicHeight")) * CmPerFt,
				NumberOrNaN(Vp, TEXT("fieldOfView")), NumberOrNaN(Vp, TEXT("aspectRatio")));
			const TSharedRef<FJsonObject> C = MakeShared<FJsonObject>();
			C->SetArrayField(TEXT("eye"), VecJson(Fr.Eye));
			C->SetArrayField(TEXT("target"), VecJson(Fr.Target));
			C->SetArrayField(TEXT("up"), VecJson(Fr.Up));
			C->SetNumberField(TEXT("fovDeg"), Fr.FovDeg);
			C->SetBoolField(TEXT("orthographic"), false);
			C->SetStringField(TEXT("mode"), Fr.bAccMode ? TEXT("acc") : TEXT("acc-direction"));
			Camera = MakeShared<FJsonValueObject>(C);
		}
		const TSharedRef<FJsonObject> V = MakeShared<FJsonObject>();
		V->SetStringField(TEXT("viewerProject"), Model->ViewerProject);
		V->SetStringField(TEXT("level"), Model->Level);
		V->SetStringField(TEXT("file"), File->File);
		V->SetArrayField(TEXT("position"), VecJson(Position));
		V->SetField(TEXT("camera"), Camera);
		V->SetNumberField(TEXT("accuracyCm"), File->AccuracyCm);
		V->SetStringField(TEXT("status"), Place->Status);
		return MakeShared<FJsonValueObject>(V);
	}

	TSharedRef<FJsonObject> BuildSnapshot(const FState& S, const FHealth& Health, const FString& GeneratedAt, const FConfig* Place)
	{
		const FNames Nm(S);
		auto Who = [&](const FString& Id) -> TSharedPtr<FJsonValue>
		{
			if (Id.IsEmpty()) return Null();
			const TSharedRef<FJsonObject> O = MakeShared<FJsonObject>();
			O->SetStringField(TEXT("id"), Id);
			const FString* N = Nm.People.Find(Id);
			if (!N) N = Nm.Companies.Find(Id);
			O->SetField(TEXT("name"), N ? TSharedPtr<FJsonValue>(MakeShared<FJsonValueString>(*N)) : Null());
			return MakeShared<FJsonValueObject>(O);
		};
		auto WhoField = [&](const TSharedPtr<FJsonObject>& O, const TCHAR* Key) { return Who(JStr(O, Key)); };
		auto Named = [&](const FString& Id, const TMap<FString, FString>& Map) -> TSharedPtr<FJsonValue>
		{
			if (Id.IsEmpty()) return Null();
			const TSharedRef<FJsonObject> O = MakeShared<FJsonObject>();
			O->SetStringField(TEXT("id"), Id);
			const FString* N = Map.Find(Id);
			O->SetField(TEXT("name"), N ? TSharedPtr<FJsonValue>(MakeShared<FJsonValueString>(*N)) : Null());
			return MakeShared<FJsonValueObject>(O);
		};

		struct FOut { double DisplayId = 0.0; bool bHasId = false; TSharedPtr<FJsonObject> Json; };
		TArray<FOut> Rows;
		for (const TPair<FString, FEntry>& P : S.Issues)
		{
			const FEntry& E = P.Value;
			const TSharedPtr<FJsonObject>& I = E.Issue;
			if (!I.IsValid()) continue;
			const TSharedRef<FJsonObject> O = MakeShared<FJsonObject>();
			O->SetStringField(TEXT("id"), JStr(I, TEXT("id")));
			double DisplayId = 0.0;
			const bool bHasId = JNum(I, TEXT("displayId"), DisplayId);
			O->SetField(TEXT("displayId"), bHasId ? Num(DisplayId) : Null());
			O->SetStringField(TEXT("title"), JStr(I, TEXT("title")));
			O->SetField(TEXT("description"), StrOrNull(JStr(I, TEXT("description"))));
			O->SetField(TEXT("status"), StrOrNull(JStr(I, TEXT("status"))));
			bool bB = false;
			O->SetField(TEXT("published"), JIsBool(I, TEXT("published"), bB) ? TSharedPtr<FJsonValue>(MakeShared<FJsonValueBoolean>(bB)) : Null());
			O->SetField(TEXT("type"), Named(JStr(I, TEXT("issueTypeId")), Nm.Types));
			O->SetField(TEXT("subtype"), Named(JStr(I, TEXT("issueSubtypeId")), Nm.Types));
			const FString Assigned = JStr(I, TEXT("assignedTo"));
			if (!Assigned.IsEmpty())
			{
				TSharedPtr<FJsonObject> A = Who(Assigned)->AsObject();
				A->SetField(TEXT("type"), StrOrNull(JStr(I, TEXT("assignedToType"))));
				O->SetObjectField(TEXT("assignedTo"), A);
			}
			else O->SetField(TEXT("assignedTo"), Null());
			O->SetField(TEXT("dueDate"), StrOrNull(JStr(I, TEXT("dueDate"))));
			O->SetField(TEXT("startDate"), StrOrNull(JStr(I, TEXT("startDate"))));
			O->SetField(TEXT("createdAt"), StrOrNull(JStr(I, TEXT("createdAt"))));
			O->SetField(TEXT("createdBy"), WhoField(I, TEXT("createdBy")));
			O->SetField(TEXT("updatedAt"), StrOrNull(JStr(I, TEXT("updatedAt"))));
			O->SetField(TEXT("updatedBy"), WhoField(I, TEXT("updatedBy")));
			O->SetField(TEXT("openedAt"), StrOrNull(JStr(I, TEXT("openedAt"))));
			O->SetField(TEXT("openedBy"), WhoField(I, TEXT("openedBy")));
			O->SetField(TEXT("closedAt"), StrOrNull(JStr(I, TEXT("closedAt"))));
			O->SetField(TEXT("closedBy"), WhoField(I, TEXT("closedBy")));
			O->SetField(TEXT("locationId"), StrOrNull(JStr(I, TEXT("locationId"))));
			O->SetField(TEXT("locationDetails"), StrOrNull(JStr(I, TEXT("locationDetails"))));
			const FString CauseId = JStr(I, TEXT("rootCauseId"));
			if (!CauseId.IsEmpty())
			{
				const TSharedRef<FJsonObject> C = MakeShared<FJsonObject>();
				C->SetStringField(TEXT("id"), CauseId);
				FString CName = JStr(I, TEXT("rootCauseTitle"));
				if (CName.IsEmpty()) if (const FString* N = Nm.Causes.Find(CauseId)) CName = *N;
				C->SetField(TEXT("name"), StrOrNull(CName));
				O->SetObjectField(TEXT("rootCause"), C);
			}
			else O->SetField(TEXT("rootCause"), Null());
			O->SetArrayField(TEXT("customAttributes"), JIsArray(I, TEXT("customAttributes")) ? JArr(I, TEXT("customAttributes")) : TArray<TSharedPtr<FJsonValue>>());
			TArray<TSharedPtr<FJsonValue>> Watchers;
			for (const TSharedPtr<FJsonValue>& W : JArr(I, TEXT("watchers")))
			{
				if (!W.IsValid() || W->Type != EJson::String || W->AsString().IsEmpty()) continue;
				Watchers.Add(Who(W->AsString()));
			}
			O->SetArrayField(TEXT("watchers"), Watchers);
			O->SetField(TEXT("gpsCoordinates"), RawOrNull(I, TEXT("gpsCoordinates")));
			O->SetNumberField(TEXT("commentCount"), JCount(I, TEXT("commentCount")));
			O->SetNumberField(TEXT("attachmentCount"), JCount(I, TEXT("attachmentCount")));
			const FString SnapUrn = JStr(I, TEXT("snapshotUrn"));
			O->SetField(TEXT("snapshotUrn"), StrOrNull(SnapUrn));
			O->SetField(TEXT("snapshot"), !E.SnapshotFile.IsEmpty() && E.SnapshotFor == SnapUrn && !SnapUrn.IsEmpty() ? StrOrNull(E.SnapshotFile) : Null());
			O->SetField(TEXT("snapshotHasMarkups"), JIsBool(I, TEXT("snapshotHasMarkups"), bB) ? TSharedPtr<FJsonValue>(MakeShared<FJsonValueBoolean>(bB)) : Null());
			O->SetField(TEXT("placements"), RawOrNull(I, TEXT("placements")));
			// the pins: every linked document, placed in UE cm when acc-issues.json knows its file
			TArray<TSharedPtr<FJsonValue>> Pins;
			for (const TSharedPtr<FJsonValue>& DV : JArr(I, TEXT("linkedDocuments")))
			{
				const TSharedPtr<FJsonObject> D = DV.IsValid() ? DV->AsObject() : nullptr;
				if (!D.IsValid()) continue;
				const TSharedPtr<FJsonObject> Details = JObj(D, TEXT("details"));
				const TSharedPtr<FJsonObject> Viewable = JObj(Details, TEXT("viewable"));
				const TSharedPtr<FJsonObject> Pos = JObj(Details, TEXT("position"));
				const TSharedPtr<FJsonObject> Vs = JObj(Details, TEXT("viewerState"));
				const TSharedRef<FJsonObject> Pin = MakeShared<FJsonObject>();
				Pin->SetField(TEXT("type"), StrOrNull(JStr(D, TEXT("type"))));
				Pin->SetField(TEXT("urn"), StrOrNull(JStr(D, TEXT("urn"))));
				double Num0 = 0.0;
				Pin->SetField(TEXT("createdAtVersion"), JNum(D, TEXT("createdAtVersion"), Num0) ? Num(Num0) : Null());
				Pin->SetField(TEXT("viewableGuid"), StrOrNull(JStr(Viewable, TEXT("guid"))));
				Pin->SetField(TEXT("viewableName"), StrOrNull(JStr(Viewable, TEXT("name"))));
				bool b3 = false;
				Pin->SetField(TEXT("is3D"), JIsBool(Viewable, TEXT("is3D"), b3) ? TSharedPtr<FJsonValue>(MakeShared<FJsonValueBoolean>(b3)) : Null());
				double X = 0, Y = 0, Z = 0;
				TSharedPtr<FJsonValue> PositionV = Null();
				if (JNum(Pos, TEXT("x"), X) && JNum(Pos, TEXT("y"), Y))
				{
					if (!JNum(Pos, TEXT("z"), Z)) Z = 0.0;
					const TSharedRef<FJsonObject> PO = MakeShared<FJsonObject>();
					PO->SetNumberField(TEXT("x"), X);
					PO->SetNumberField(TEXT("y"), Y);
					PO->SetNumberField(TEXT("z"), Z);
					PositionV = MakeShared<FJsonValueObject>(PO);
				}
				Pin->SetField(TEXT("position"), PositionV);
				Pin->SetField(TEXT("objectId"), JNum(Details, TEXT("objectId"), Num0) ? Num(Num0) : Null());
				const FString ExternalId = JStr(Details, TEXT("externalId"));
				Pin->SetField(TEXT("externalId"), StrOrNull(ExternalId));
				const TSharedPtr<FJsonValue> Viewport = RawOrNull(Vs, TEXT("viewport"));
				const TSharedPtr<FJsonValue> GlobalOffset = RawOrNull(Vs, TEXT("globalOffset"));
				Pin->SetField(TEXT("viewport"), Viewport);
				Pin->SetField(TEXT("globalOffset"), GlobalOffset);
				Pin->SetField(TEXT("ifcGuid"), StrOrNull(UniqueIdToIfcGuid(ExternalId)));
				Pin->SetField(TEXT("viewer"), PlacePin(Pin, PositionV, Viewport, GlobalOffset, Place));
				Pins.Add(MakeShared<FJsonValueObject>(Pin));
			}
			O->SetArrayField(TEXT("pins"), Pins);
			TArray<TSharedPtr<FJsonValue>> Comments;
			for (const TSharedPtr<FJsonObject>& C : E.Comments)
			{
				const TSharedRef<FJsonObject> CO = MakeShared<FJsonObject>();
				CO->SetField(TEXT("id"), RawOrNull(C, TEXT("id")));
				const TSharedPtr<FJsonValue> Body = RawOrNull(C, TEXT("body"));
				CO->SetField(TEXT("body"), Body->Type == EJson::Null ? TSharedPtr<FJsonValue>(MakeShared<FJsonValueString>(FString())) : Body);
				CO->SetField(TEXT("createdAt"), RawOrNull(C, TEXT("createdAt")));
				CO->SetField(TEXT("createdBy"), WhoField(C, TEXT("createdBy")));
				Comments.Add(MakeShared<FJsonValueObject>(CO));
			}
			O->SetArrayField(TEXT("comments"), Comments);
			TArray<TSharedPtr<FJsonValue>> Attachments;
			for (const TSharedPtr<FJsonObject>& A : E.Attachments)
			{
				const TSharedRef<FJsonObject> AO = MakeShared<FJsonObject>();
				AO->SetField(TEXT("id"), RawOrNull(A, TEXT("attachmentId")));
				TSharedPtr<FJsonValue> Name = RawOrNull(A, TEXT("displayName"));
				if (Name->Type == EJson::Null) Name = RawOrNull(A, TEXT("fileName"));
				AO->SetField(TEXT("name"), Name);
				AO->SetField(TEXT("type"), RawOrNull(A, TEXT("attachmentType")));
				AO->SetField(TEXT("fileType"), RawOrNull(A, TEXT("fileType")));
				AO->SetField(TEXT("size"), RawOrNull(A, TEXT("fileSize")));
				AO->SetField(TEXT("version"), RawOrNull(A, TEXT("version")));
				AO->SetField(TEXT("createdAt"), RawOrNull(A, TEXT("createdOn")));
				AO->SetField(TEXT("createdBy"), WhoField(A, TEXT("createdBy")));
				const FString* Media = E.Media.Find(MediaKey(A));
				AO->SetField(TEXT("media"), Media ? StrOrNull(*Media) : Null());
				Attachments.Add(MakeShared<FJsonValueObject>(AO));
			}
			O->SetArrayField(TEXT("attachments"), Attachments);
			FOut& R = Rows.AddDefaulted_GetRef();
			R.DisplayId = bHasId ? DisplayId : 0.0;
			R.Json = O;
		}
		Rows.StableSort([](const FOut& A, const FOut& B) { return A.DisplayId > B.DisplayId; });

		const TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
		Root->SetStringField(TEXT("schema"), TEXT("lecg-acc-issues@1"));
		Root->SetStringField(TEXT("projectId"), S.ProjectId);
		Root->SetField(TEXT("modelUrn"), StrOrNull(S.ModelUrn));
		Root->SetField(TEXT("placementStatus"), Place ? StrOrNull(Place->Status) : Null());
		TArray<TSharedPtr<FJsonValue>> Models;
		if (Place)
		{
			for (const FPlaceModel& M : Place->Models)
			{
				const TSharedRef<FJsonObject> MO = MakeShared<FJsonObject>();
				MO->SetStringField(TEXT("key"), M.Key);
				MO->SetStringField(TEXT("viewerProject"), M.ViewerProject);
				MO->SetStringField(TEXT("level"), M.Level);
				TArray<TSharedPtr<FJsonValue>> Files, Urns;
				for (const FPlaceFile& F : M.Files) { Files.Add(MakeShared<FJsonValueString>(F.File)); Urns.Add(MakeShared<FJsonValueString>(F.LineageUrn)); }
				MO->SetArrayField(TEXT("files"), Files);
				MO->SetArrayField(TEXT("urns"), Urns);
				Models.Add(MakeShared<FJsonValueObject>(MO));
			}
		}
		Root->SetArrayField(TEXT("models"), Models);
		Root->SetStringField(TEXT("generatedAt"), GeneratedAt);
		const TSharedRef<FJsonObject> H = MakeShared<FJsonObject>();
		H->SetStringField(TEXT("state"), Health.State);
		H->SetField(TEXT("lastSuccessAt"), StrOrNull(Health.LastSuccessAt));
		H->SetField(TEXT("lastError"), StrOrNull(Health.LastError));
		H->SetNumberField(TEXT("requestsLastMinute"), Health.RequestsLastMinute);
		H->SetField(TEXT("pausedUntil"), StrOrNull(Health.PausedUntil));
		Root->SetObjectField(TEXT("health"), H);
		Root->SetField(TEXT("watermark"), StrOrNull(S.Watermark));
		Root->SetNumberField(TEXT("issueCount"), Rows.Num());
		TArray<TSharedPtr<FJsonValue>> DeletedIds;
		for (const TPair<FString, FDeleted>& D : S.Deleted) DeletedIds.Add(MakeShared<FJsonValueString>(D.Key));
		Root->SetArrayField(TEXT("deletedIds"), DeletedIds);
		TArray<TSharedPtr<FJsonValue>> Issues;
		for (const FOut& R : Rows) Issues.Add(MakeShared<FJsonValueObject>(R.Json));
		Root->SetArrayField(TEXT("issues"), Issues);
		return Root;
	}

	uint32 SnapshotDataHash(const TSharedRef<FJsonObject>& Snapshot)
	{
		const TSharedRef<FJsonObject> Data = MakeShared<FJsonObject>();
		for (const TPair<FString, TSharedPtr<FJsonValue>>& P : Snapshot->Values)
		{
			if (P.Key == TEXT("generatedAt") || P.Key == TEXT("health")) continue;
			Data->SetField(P.Key, P.Value);
		}
		const FString Text = CompactJson(Data.ToSharedPtr());
		return FCrc::StrCrc32(*Text);
	}
}

// --- the client ----------------------------------------------------------------------------------------------------------------

// a namespace alias, not a using-directive: unity builds merge this file with others, and a file-scope `using namespace` would
// put AccI::JStr / Num / Null in front of every later file
namespace AccI = CelestialAccImpl;

FCelestialAccClient::FCelestialAccClient(const CelestialAcc::FConfig& InConfig, FDeps InDeps)
	: Config(InConfig), Deps(MoveTemp(InDeps)), Gate(AccI::GatePerMinute)
{
	State.ProjectId = Config.ProjectId;
	State.ModelUrn = Config.AllLineages();
}

FCelestialAccClient::~FCelestialAccClient()
{
	*Alive = false;
	Alive.Reset();
	if (Deps.bPurgeOnExit) PurgeCache();
}

void FCelestialAccClient::SetOwnerKey(const FString& Key)
{
	if (Key == OwnerKey) return;
	OwnerKey = Key;
	bCacheTried = false;
	SnapshotHash = 0;      // data synced before the key was known is written under it at the next Publish
}

FString FCelestialAccClient::CacheFile() const
{
	return Deps.CacheDir.IsEmpty() || OwnerKey.IsEmpty() ? FString() : FPaths::Combine(Deps.CacheDir, FString::Printf(TEXT("issues-%s.json"), *OwnerKey));
}

FString FCelestialAccClient::GetMediaDir() const
{
	return Deps.CacheDir.IsEmpty() ? FString() : FPaths::Combine(Deps.CacheDir, TEXT("media"));
}

void FCelestialAccClient::LoadCache()
{
	// the last snapshot of this project on this PC: shown "AS OF" its time until the first sync answers
	const FString File = CacheFile();
	if (File.IsEmpty()) return;
	FString Json;
	if (!FFileHelper::LoadFileToString(Json, *File)) return;
	const TSharedPtr<FJsonObject> Root = AccI::ParseObject(Json);
	if (!Root.IsValid() || AccI::JStr(Root, TEXT("schema")) != TEXT("lecg-acc-issues@1") || AccI::JStr(Root, TEXT("projectId")) != Config.ProjectId) return;
	SnapshotJson = Json;
	SnapshotSerial = ++AccI::GSnapshotSerials;
	UE_LOG(LogCelestialAcc, Display, TEXT("ACC client: cached snapshot of %s loaded (%d issues)"), *Config.ProjectId, AccI::JArr(Root, TEXT("issues")).Num());
}

void FCelestialAccClient::PurgeCache()
{
	if (Deps.CacheDir.IsEmpty()) return;
	IFileManager::Get().DeleteDirectory(*Deps.CacheDir, false, true);
	if (!Alive.IsValid()) return;      // from the destructor: nothing to show any more
	SnapshotJson.Reset();
	SnapshotSerial = ++AccI::GSnapshotSerials;
}

FString FCelestialAccClient::NameOf(const FString& Id) const
{
	const FString* N = Names.Find(Id);
	return N ? *N : FString();
}

int32 FCelestialAccClient::GetSentLastMinute(double Now)
{
	SentStamps.RemoveAll([Now](double S) { return Now - S >= 60.0; });
	return SentStamps.Num();
}

CelestialAcc::FHealth FCelestialAccClient::GetHealth(double Now)
{
	CelestialAcc::FHealth H;
	H.RequestsLastMinute = Gate.RequestsLastMinute(Now);
	const bool bPaused = Gate.GetPausedUntil() > Now;
	if (bPaused) H.PausedUntil = CelestialAcc::IsoUtc(FDateTime::UtcNow() + FTimespan::FromSeconds(Gate.GetPausedUntil() - Now));
	H.LastError = LastError;
	if (LastSuccessAt >= 0.0) H.LastSuccessAt = CelestialAcc::IsoUtc(LastSuccessUtc);
	H.State = TEXT("live");
	if (bAuthBroken) H.State = TEXT("reconnect_required");
	else if (bPaused) H.State = TEXT("rate_limited");
	else if (LastSuccessAt < 0.0) H.State = LastError.IsEmpty() ? TEXT("starting") : TEXT("error");
	else if (Now - LastSuccessAt > 3.0 * LastTickInterval + 30.0) H.State = LastError.IsEmpty() ? TEXT("stale") : TEXT("error");
	return H;
}

void FCelestialAccClient::Prioritize(const FString& IssueId)
{
	if (!State.Issues.Contains(IssueId)) return;
	Priority.AddUnique(IssueId);
	if (!bInCycle) NextCycleAt = 0.0;
}

void FCelestialAccClient::Tick(double Now, bool bInViewerActive)
{
	const bool bWasActive = bViewerActive;
	bViewerActive = bInViewerActive;
	// the mode opened: the fast cadence starts at once (feedLoop.ts run() wakes early for the viewer)
	if (bViewerActive && !bWasActive && !bInCycle) NextCycleAt = FMath::Min(NextCycleAt, Now);
	if (!bCacheTried && !OwnerKey.IsEmpty())
	{
		bCacheTried = true;
		if (LastSuccessAt < 0.0) LoadCache();     // this user's last snapshot, "AS OF" its time until the first sync answers
	}
	if (!bInCycle && Now >= NextCycleAt) StartCycle(Now);
	Pump(Now);
	// once a minute while anything ran: the budget line (steady ~7/min, cap 30/min gated)
	if (Now - LastMinuteLogAt >= 60.0)
	{
		const int32 Sent = GetSentLastMinute(Now), Gated = Gate.RequestsLastMinute(Now);
		if (Sent > 0 || LastMinuteLogAt < 0.0)
		{
			UE_LOG(LogCelestialAcc, Display, TEXT("ACC client: minute - %d requests (%d ACC Issues), state %s, %d issues, viewer %d"), Sent, Gated,
				*GetHealth(Now).State, State.Issues.Num(), bViewerActive ? 1 : 0);
		}
		LastMinuteLogAt = Now;
	}
}

// --- the background sync --------------------------------------------------------------------------------------------------------

void FCelestialAccClient::StartCycle(double Now)
{
	bInCycle = true;
	CycleError.Reset();
	bFirstSync = State.Watermark.IsEmpty();
	Gate.SetPerMinute(bFirstSync ? AccI::GateInitialPerMinute : AccI::GatePerMinute, Now);
	Steps.Reset();
	if (Now - LastReferenceAt >= AccI::ReferenceEverySec) Steps.Add([this](TFunction<void()> Next) { StepReference(MoveTemp(Next)); });
	if (Now - LastUsersAt >= AccI::UsersEverySec) Steps.Add([this](TFunction<void()> Next) { StepPeople(MoveTemp(Next)); });
	Steps.Add([this](TFunction<void()> Next) { StepIssues(false, CelestialAcc::DeltaSince(State.Watermark), false, MoveTemp(Next)); });
	if (Now - LastDeletedAt >= AccI::DeletedEverySec) Steps.Add([this](TFunction<void()> Next) { StepIssues(true, CelestialAcc::DeltaSince(State.DeletedWatermark), false, MoveTemp(Next)); });
	if (!bFirstSync && Now - LastReconcileAt >= AccI::ReconcileEverySec) Steps.Add([this](TFunction<void()> Next) { StepIssues(false, FString(), true, MoveTemp(Next)); });
	else if (bFirstSync) LastReconcileAt = Now;
	Steps.Add([this](TFunction<void()> Next) { StepDetails(MoveTemp(Next)); });
	RunStep(0);
}

void FCelestialAccClient::RunStep(int32 Index)
{
	if (!bInCycle) return;
	StepIndex = Index;
	if (!Steps.IsValidIndex(Index)) { EndCycle(true, FString()); return; }
	TWeakPtr<bool> Weak = Alive;
	Steps[Index]([this, Weak, Index]() { if (Weak.IsValid()) RunStep(Index + 1); });
}

void FCelestialAccClient::EndCycle(bool bOk, const FString& Error)
{
	const double Now = FPlatformTime::Seconds();
	bInCycle = false;      // Steps stay until the next StartCycle: a step may still be on the stack (a request refused at once)
	if (bOk)
	{
		LastSuccessAt = Now;
		LastSuccessUtc = FDateTime::UtcNow();
		LastTickInterval = bViewerActive ? AccI::FastPollSec : AccI::SlowPollSec;
		LastError.Reset();
		bAuthBroken = false;
	}
	else
	{
		LastError = Error;
		UE_LOG(LogCelestialAcc, Warning, TEXT("ACC client: sync failed: %s"), *Error);
	}
	Priority.Reset();
	Publish();
	NextCycleAt = Now + (bAuthBroken ? 60.0 : bViewerActive ? AccI::FastPollSec : AccI::SlowPollSec);
	UE_LOG(LogCelestialAcc, Verbose, TEXT("ACC client: sync %s, %d issues, %d requests in the last minute (%d gated)"), bOk ? TEXT("ok") : TEXT("failed"),
		State.Issues.Num(), GetSentLastMinute(Now), Gate.RequestsLastMinute(Now));
}

void FCelestialAccClient::Publish()
{
	// Nothing before the first answered sync: the cached snapshot (if any) stays on screen "AS OF" its time, and an empty state
	// would read "No issues on this model in ACC yet". The health line (GetHealth, read live) says why it is not live yet
	if (LastSuccessAt < 0.0) return;
	const double Now = FPlatformTime::Seconds();
	const TSharedRef<FJsonObject> Snap = CelestialAcc::BuildSnapshot(State, GetHealth(Now), CelestialAcc::IsoUtc(FDateTime::UtcNow()), &Config);
	const uint32 Hash = CelestialAcc::SnapshotDataHash(Snap);
	if (Hash == SnapshotHash && !SnapshotJson.IsEmpty()) return;     // the same data: no new text, no re-read, no write
	SnapshotHash = Hash;
	SnapshotJson = CelestialAcc::CompactJson(Snap.ToSharedPtr());
	SnapshotSerial = ++AccI::GSnapshotSerials;
	const FString File = CacheFile();
	if (File.IsEmpty()) return;      // only under its owner's key (SetOwnerKey makes the next Publish write it)
	IFileManager::Get().MakeDirectory(*Deps.CacheDir, true);
	const FString Tmp = File + TEXT(".tmp");
	if (FFileHelper::SaveStringToFile(SnapshotJson, *Tmp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM)) IFileManager::Get().Move(*File, *Tmp, true, true);
}

void FCelestialAccClient::GetAllPages(TFunction<FString(int32, int32)> BuildUrl, bool bGated, int32 Limit,
	TFunction<void(int32, TArray<TSharedPtr<FJsonValue>>&)> Done)
{
	struct FPager
	{
		TFunction<FString(int32, int32)> Url;
		TFunction<void(int32, TArray<TSharedPtr<FJsonValue>>&)> Done;
		bool bGated = false;
		int32 Limit = 100, Offset = 0, Page = 0;
		TArray<TSharedPtr<FJsonValue>> Items;
	};
	const TSharedRef<FPager> P = MakeShared<FPager>();
	P->Url = MoveTemp(BuildUrl);
	P->Done = MoveTemp(Done);
	P->bGated = bGated;
	P->Limit = Limit;
	TWeakPtr<bool> Weak = Alive;
	// one page, then the next from its answer: each request's Done holds the fetcher strongly (Self), so it lives exactly as long
	// as the chain of pages
	TSharedRef<TFunction<void()>> Fetch = MakeShared<TFunction<void()>>();
	TWeakPtr<TFunction<void()>> WeakFetch = Fetch;
	*Fetch = [this, P, Weak, WeakFetch]()
	{
		FRequest R;
		R.Url = P->Url(P->Offset, P->Limit);
		R.bGated = P->bGated;
		const TSharedPtr<TFunction<void()>> Self = WeakFetch.Pin();
		R.Done = [P, Weak, Self](const FResponse& Resp)
		{
			if (!Weak.IsValid()) return;
			if (!Resp.IsOk()) { P->Done(Resp.Status, P->Items); return; }
			const TSharedPtr<FJsonObject> Body = AccI::ParseObject(Resp.Text);
			const TArray<TSharedPtr<FJsonValue>>& Batch = AccI::JArr(Body, TEXT("results"));
			P->Items.Append(Batch);
			double Total = -1.0;
			const bool bTotal = AccI::JNum(AccI::JObj(Body, TEXT("pagination")), TEXT("totalResults"), Total);
			P->Offset += P->Limit;
			++P->Page;
			if (Batch.Num() < P->Limit || (bTotal && P->Offset >= Total) || P->Page >= 200 || !Self.IsValid())
			{
				TArray<TSharedPtr<FJsonValue>> All = MoveTemp(P->Items);
				P->Done(200, All);
				return;
			}
			(*Self)();
		};
		Send(MoveTemp(R), false);
	};
	(*Fetch)();
}

void FCelestialAccClient::StepReference(TFunction<void()> Next)
{
	const FString P = AccI::Enc(Config.ProjectId);
	TWeakPtr<bool> Weak = Alive;
	GetAllPages([P](int32 Offset, int32 Limit) { return FString::Printf(TEXT("%s/construction/issues/v1/projects/%s/issue-types?include=subtypes&limit=%d&offset=%d"), AccI::ApiBase, *P, Limit, Offset); },
		true, 100, [this, Weak, P, Next](int32 Status, TArray<TSharedPtr<FJsonValue>>& Types) mutable
	{
		if (!Weak.IsValid()) return;
		if (Status == 200) { State.IssueTypes.Reset(); for (const TSharedPtr<FJsonValue>& V : Types) if (V.IsValid() && V->AsObject().IsValid()) State.IssueTypes.Add(V->AsObject()); }
		const int32 TypesStatus = Status;
		GetAllPages([P](int32 Offset, int32 Limit) { return FString::Printf(TEXT("%s/construction/issues/v1/projects/%s/issue-root-cause-categories?include=rootcauses&limit=%d&offset=%d"), AccI::ApiBase, *P, Limit, Offset); },
			true, 100, [this, Weak, P, Next, TypesStatus](int32 CauseStatus, TArray<TSharedPtr<FJsonValue>>& Causes) mutable
		{
			if (!Weak.IsValid()) return;
			if (CauseStatus == 200) { State.RootCauses.Reset(); for (const TSharedPtr<FJsonValue>& V : Causes) if (V.IsValid() && V->AsObject().IsValid()) State.RootCauses.Add(V->AsObject()); }
			// users/me: what this user may do with issues here (create, the statuses a new issue may take) - phase D's form
			FRequest R;
			R.Url = FString::Printf(TEXT("%s/construction/issues/v1/projects/%s/users/me"), AccI::ApiBase, *P);
			R.bGated = true;
			R.Done = [this, Weak, Next, TypesStatus, CauseStatus](const FResponse& Resp) mutable
			{
				if (!Weak.IsValid()) return;
				if (Resp.IsOk()) Me = AccI::ParseObject(Resp.Text);
				State.ReferenceAt = CelestialAcc::IsoUtc(FDateTime::UtcNow());
				LastReferenceAt = FPlatformTime::Seconds();
				UE_LOG(LogCelestialAcc, Display, TEXT("ACC client: reference - issue types %s, root causes %s, users/me HTTP %d"),
					TypesStatus == 200 ? *FString::FromInt(State.IssueTypes.Num()) : *FString::Printf(TEXT("HTTP %d"), TypesStatus),
					CauseStatus == 200 ? *FString::FromInt(State.RootCauses.Num()) : *FString::Printf(TEXT("HTTP %d"), CauseStatus), Resp.Status);
				Next();
			};
			Send(MoveTemp(R), false);
		});
	});
}

void FCelestialAccClient::StepPeople(TFunction<void()> Next)
{
	// Admin API (its own quota): assignee, creator and watcher names. Answers 403 to a user who is not a project admin or a
	// token without account:read; the names then stay ids ("Unknown member") - never an email
	const FString P = AccI::Enc(Config.ProjectId);
	TWeakPtr<bool> Weak = Alive;
	GetAllPages([P](int32 Offset, int32 Limit) { return FString::Printf(TEXT("%s/construction/admin/v1/projects/%s/users?limit=%d&offset=%d"), AccI::ApiBase, *P, Limit, Offset); },
		false, 200, [this, Weak, P, Next](int32 UsersStatus, TArray<TSharedPtr<FJsonValue>>& Users) mutable
	{
		if (!Weak.IsValid()) return;
		if (UsersStatus == 200) { State.Users.Reset(); for (const TSharedPtr<FJsonValue>& V : Users) if (V.IsValid() && V->AsObject().IsValid()) State.Users.Add(V->AsObject()); }
		GetAllPages([P](int32 Offset, int32 Limit) { return FString::Printf(TEXT("%s/construction/admin/v1/projects/%s/companies?limit=%d&offset=%d"), AccI::ApiBase, *P, Limit, Offset); },
			false, 200, [this, Weak, Next, UsersStatus](int32 CompaniesStatus, TArray<TSharedPtr<FJsonValue>>& Companies) mutable
		{
			if (!Weak.IsValid()) return;
			if (CompaniesStatus == 200) { State.Companies.Reset(); for (const TSharedPtr<FJsonValue>& V : Companies) if (V.IsValid() && V->AsObject().IsValid()) State.Companies.Add(V->AsObject()); }
			Names.Reset();
			const CelestialAcc::FState& S = State;
			for (const TSharedPtr<FJsonObject>& U : S.Users)
			{
				const FString N = AccI::JStr(U, TEXT("name"));
				if (N.IsEmpty()) continue;
				if (!AccI::JStr(U, TEXT("autodeskId")).IsEmpty()) Names.Add(AccI::JStr(U, TEXT("autodeskId")), N);
				if (!AccI::JStr(U, TEXT("id")).IsEmpty()) Names.Add(AccI::JStr(U, TEXT("id")), N);
			}
			for (const TSharedPtr<FJsonObject>& C : S.Companies) if (!AccI::JStr(C, TEXT("name")).IsEmpty()) Names.Add(AccI::JStr(C, TEXT("id")), AccI::JStr(C, TEXT("name")));
			State.UsersAt = CelestialAcc::IsoUtc(FDateTime::UtcNow());
			LastUsersAt = FPlatformTime::Seconds();
			UE_LOG(LogCelestialAcc, Display, TEXT("ACC client: people - users %s, companies %s"),
				UsersStatus == 200 ? *FString::FromInt(State.Users.Num()) : *FString::Printf(TEXT("HTTP %d"), UsersStatus),
				CompaniesStatus == 200 ? *FString::FromInt(State.Companies.Num()) : *FString::Printf(TEXT("HTTP %d"), CompaniesStatus));
			Next();
		});
	});
}

void FCelestialAccClient::StepIssues(bool bDeletedPass, const FString& Since, bool bReconcile, TFunction<void()> Next)
{
	const FString Pid = Config.ProjectId, Model = State.ModelUrn;
	TWeakPtr<bool> Weak = Alive;
	GetAllPages([Pid, Model, bDeletedPass, Since](int32 Offset, int32 Limit)
		{ return CelestialAcc::BuildIssueListUrl(Pid, Limit, Offset, bDeletedPass, Since, Model, TEXT("updatedAt")); },
		true, 100, [this, Weak, bDeletedPass, bReconcile, Next](int32 Status, TArray<TSharedPtr<FJsonValue>>& Items) mutable
	{
		if (!Weak.IsValid()) return;
		if (Status != 200)
		{
			if (Status == 401) bAuthBroken = true;
			EndCycle(false, FString::Printf(TEXT("GET issues (%s) answered %s"), bReconcile ? TEXT("reconcile") : bDeletedPass ? TEXT("deleted") : TEXT("delta"),
				Status == -1 ? TEXT("signed out") : *FString::Printf(TEXT("HTTP %d"), Status)));
			return;
		}
		const CelestialAcc::FMerge M = CelestialAcc::MergeIssuePage(State, Items, bDeletedPass);
		for (const FString& Id : M.NeedComments) PendingComments.Add(Id);
		for (const FString& Id : M.NeedAttachments) PendingAttachments.Add(Id);
		for (const FString& Id : M.NeedSnapshot) PendingSnapshots.Add(Id);
		const double Now = FPlatformTime::Seconds();
		if (bReconcile)
		{
			TSet<FString> Listed;
			for (const TSharedPtr<FJsonValue>& V : Items) Listed.Add(AccI::JStr(V.IsValid() ? V->AsObject() : nullptr, TEXT("id")));
			const TArray<FString> Removed = CelestialAcc::ReconcileIssueIds(State, Listed);
			LastReconcileAt = Now;
			UE_LOG(LogCelestialAcc, Display, TEXT("ACC client: reconcile - %d listed, %d removed"), Items.Num(), Removed.Num());
		}
		if (bDeletedPass) LastDeletedAt = Now;
		if (M.Changed.Num() || M.Removed.Num())
		{
			UE_LOG(LogCelestialAcc, Display, TEXT("ACC client: %s - %d changed, %d removed (%d issues)"), bDeletedPass ? TEXT("deleted") : TEXT("delta"),
				M.Changed.Num(), M.Removed.Num(), State.Issues.Num());
		}
		Next();
	});
}

void FCelestialAccClient::StepDetails(TFunction<void()> Next)
{
	// the issue the viewer opened first, then the queues, at most AccI::DetailPerTick calls (feedLoop.ts syncDetails)
	struct FWalk
	{
		TArray<FString> Order;
		int32 Index = 0, Budget = AccI::DetailPerTick;
		TFunction<void()> Next;
	};
	const TSharedRef<FWalk> W = MakeShared<FWalk>();
	for (const FString& Id : Priority) W->Order.AddUnique(Id);
	for (const FString& Id : PendingComments) W->Order.AddUnique(Id);
	for (const FString& Id : PendingAttachments) W->Order.AddUnique(Id);
	W->Next = MoveTemp(Next);
	TWeakPtr<bool> Weak = Alive;
	const TSharedRef<TFunction<void()>> Step = MakeShared<TFunction<void()>>();
	TWeakPtr<TFunction<void()>> WeakStep = Step;
	*Step = [this, W, Weak, WeakStep]()
	{
		const TSharedPtr<TFunction<void()>> Self = WeakStep.Pin();
		while (W->Index < W->Order.Num())
		{
			const FString Id = W->Order[W->Index++];
			if (W->Budget <= 0) continue;
			if (!State.Issues.Contains(Id))
			{
				PendingComments.Remove(Id);
				PendingAttachments.Remove(Id);
				Priority.Remove(Id);
				continue;
			}
			const bool bWantComments = Priority.Contains(Id) || PendingComments.Contains(Id);
			const bool bWantAttachments = Priority.Contains(Id) || PendingAttachments.Contains(Id);
			const FString P = AccI::Enc(Config.ProjectId), I = AccI::Enc(Id);
			auto Attachments = [this, W, Weak, Self, Id, P, I, bWantAttachments]()
			{
				if (!Weak.IsValid()) return;
				if (!bWantAttachments) { (*Self)(); return; }
				FRequest R;
				R.Url = FString::Printf(TEXT("%s/construction/issues/v1/projects/%s/attachments/%s/items"), AccI::ApiBase, *P, *I);
				R.bGated = true;
				R.Done = [this, W, Weak, Self, Id](const FResponse& Resp)
				{
					if (!Weak.IsValid()) return;
					PendingAttachments.Remove(Id);
					--W->Budget;
					if (!Resp.IsOk()) { (*Self)(); return; }
					const TSharedPtr<FJsonObject> AttJson = AccI::ParseObject(Resp.Text);
					CelestialAcc::SetAttachments(State, Id, AccI::JArr(AttJson, TEXT("attachments")));
					SyncMedia(Id, [Self, Weak]() { if (Weak.IsValid()) (*Self)(); });
				};
				Send(MoveTemp(R), false);
			};
			if (bWantComments)
			{
				GetAllPages([P, I](int32 Offset, int32 Limit) { return FString::Printf(TEXT("%s/construction/issues/v1/projects/%s/issues/%s/comments?limit=%d&offset=%d&sortBy=createdAt"), AccI::ApiBase, *P, *I, Limit, Offset); },
					true, 100, [this, W, Weak, Id, Attachments](int32 Status, TArray<TSharedPtr<FJsonValue>>& Items) mutable
				{
					if (!Weak.IsValid()) return;
					if (Status == 200) CelestialAcc::SetComments(State, Id, Items);
					PendingComments.Remove(Id);
					--W->Budget;
					Attachments();
				});
			}
			else Attachments();
			return;
		}
		// then the ACC snapshots, then the cycle ends (the walk's last strong reference goes with this frame)
		TFunction<void()> Then = MoveTemp(W->Next);
		StepSnapshots(MoveTemp(Then));
	};
	(*Step)();
}

void FCelestialAccClient::SyncMedia(const FString& IssueId, TFunction<void()> Next)
{
	const CelestialAcc::FEntry* E = State.Issues.Find(IssueId);
	if (!E || GetMediaDir().IsEmpty()) { Next(); return; }
	struct FTodo { FString Key, File, Urn; };
	TArray<FTodo> Todo;
	for (const TSharedPtr<FJsonObject>& A : E->Attachments)
	{
		double Size = 0.0;
		if (!CelestialAcc::IsImageAttachment(A) || (AccI::JNum(A, TEXT("fileSize"), Size) && Size > AccI::MediaMaxBytes)) continue;
		const FString Key = CelestialAcc::MediaKey(A), File = CelestialAcc::MediaFileName(A);
		const FString* Have = E->Media.Find(Key);
		if (Have && *Have == File && FPaths::FileExists(FPaths::Combine(GetMediaDir(), File))) continue;
		const FString Urn = AccI::JStr(A, TEXT("storageUrn"));
		if (!Urn.IsEmpty()) Todo.Add({ Key, File, Urn });
	}
	if (Todo.Num() == 0) { Next(); return; }
	const TSharedRef<TArray<FTodo>> List = MakeShared<TArray<FTodo>>(MoveTemp(Todo));
	const TSharedRef<int32> At = MakeShared<int32>(0);
	TWeakPtr<bool> Weak = Alive;
	const TSharedRef<TFunction<void()>> One = MakeShared<TFunction<void()>>();
	TWeakPtr<TFunction<void()>> WeakOne = One;
	*One = [this, List, At, Weak, WeakOne, IssueId, Next]()
	{
		const TSharedPtr<TFunction<void()>> Self = WeakOne.Pin();
		if (*At >= List->Num() || !Self.IsValid()) { Next(); return; }
		const FTodo T = (*List)[(*At)++];
		DownloadOss(T.Urn, T.File, [this, Weak, Self, IssueId, T](bool bOk)
		{
			if (!Weak.IsValid()) return;
			if (bOk) if (CelestialAcc::FEntry* En = State.Issues.Find(IssueId)) En->Media.Add(T.Key, T.File);
			(*Self)();
		});
	};
	(*One)();
}

void FCelestialAccClient::StepSnapshots(TFunction<void()> Next)
{
	// ACC's snapshot image per issue: the opened issue first, then a few per sync (OSS quota, not Issues)
	TArray<FString> Order;
	for (const FString& Id : Priority) Order.AddUnique(Id);
	for (const FString& Id : PendingSnapshots) Order.AddUnique(Id);
	struct FWalk { TArray<FString> Order; int32 Index = 0, Budget = AccI::SnapshotsPerTick; TFunction<void()> Next; };
	const TSharedRef<FWalk> W = MakeShared<FWalk>();
	W->Order = MoveTemp(Order);
	W->Next = MoveTemp(Next);
	TWeakPtr<bool> Weak = Alive;
	const TSharedRef<TFunction<void()>> Step = MakeShared<TFunction<void()>>();
	TWeakPtr<TFunction<void()>> WeakStep = Step;
	*Step = [this, W, Weak, WeakStep]()
	{
		const TSharedPtr<TFunction<void()>> Self = WeakStep.Pin();
		while (W->Index < W->Order.Num() && W->Budget > 0 && Self.IsValid())
		{
			const FString Id = W->Order[W->Index++];
			CelestialAcc::FEntry* E = State.Issues.Find(Id);
			const FString Urn = E ? AccI::JStr(E->Issue, TEXT("snapshotUrn")) : FString();
			if (!E || Urn.IsEmpty() || GetMediaDir().IsEmpty()) { PendingSnapshots.Remove(Id); continue; }
			const FString File = CelestialAcc::SnapshotFileName(Id, Urn);
			if (E->SnapshotFor == Urn && E->SnapshotFile == File && FPaths::FileExists(FPaths::Combine(GetMediaDir(), File))) { PendingSnapshots.Remove(Id); continue; }
			--W->Budget;
			DownloadOss(Urn, File, [this, Weak, Self, Id, Urn, File](bool bOk)
			{
				if (!Weak.IsValid()) return;
				if (bOk) if (CelestialAcc::FEntry* En = State.Issues.Find(Id)) { En->SnapshotFor = Urn; En->SnapshotFile = File; }
				PendingSnapshots.Remove(Id);
				(*Self)();
			});
			return;
		}
		TFunction<void()> Then = MoveTemp(W->Next);
		if (Then) Then();
	};
	(*Step)();
}

void FCelestialAccClient::DownloadOss(const FString& StorageUrn, const FString& File, TFunction<void(bool)> Done)
{
	FString Bucket, Key;
	if (!CelestialAcc::ParseStorageUrn(StorageUrn, Bucket, Key) || GetMediaDir().IsEmpty()) { Done(false); return; }
	TWeakPtr<bool> Weak = Alive;
	FRequest R;
	// useCdn: a CloudFront URL on Autodesk's own host instead of an S3 one (the viewer talks to *.autodesk.com)
	R.Url = FString::Printf(TEXT("%s/oss/v2/buckets/%s/objects/%s/signeds3download?useCdn=true"), AccI::ApiBase, *AccI::Enc(Bucket), *AccI::Enc(Key));
	R.Done = [this, Weak, File, Done](const FResponse& Resp)
	{
		if (!Weak.IsValid()) return;
		const FString Url = Resp.IsOk() ? AccI::JStr(AccI::ParseObject(Resp.Text), TEXT("url")) : FString();
		if (Url.IsEmpty() || !Url.StartsWith(TEXT("https://"), ESearchCase::IgnoreCase))
		{
			UE_LOG(LogCelestialAcc, Display, TEXT("ACC client: media %s skipped (signeds3download HTTP %d)"), *File, Resp.Status);
			Done(false);
			return;
		}
		static bool bHostLogged = false;
		if (!bHostLogged) { bHostLogged = true; UE_LOG(LogCelestialAcc, Display, TEXT("ACC client: media downloads come from %s"), *AccI::HostOf(Url)); }
		FRequest G;
		G.Url = Url;
		G.bBearer = false;       // a signed URL: never the token
		G.bBinary = true;
		G.TimeoutSec = 60.f;
		G.Done = [this, Weak, File, Done](const FResponse& Media)
		{
			if (!Weak.IsValid()) return;
			if (!Media.IsOk() || Media.Bytes.Num() == 0 || Media.Bytes.Num() > AccI::MediaMaxBytes) { Done(false); return; }
			IFileManager::Get().MakeDirectory(*GetMediaDir(), true);
			Done(FFileHelper::SaveArrayToFile(Media.Bytes, *FPaths::Combine(GetMediaDir(), File)));
		};
		Send(MoveTemp(G), false);
	};
	Send(MoveTemp(R), false);
}

// --- the request engine ---------------------------------------------------------------------------------------------------------

void FCelestialAccClient::Send(FRequest Request, bool bUrgent)
{
	Request.bUrgent = bUrgent;
	(bUrgent ? Urgent : Background).Add(MoveTemp(Request));
	Pump(FPlatformTime::Seconds());
}

void FCelestialAccClient::Pump(double Now)
{
	if (bBusy || Now < RetryAt) return;
	// requests their owner withdrew before they went out (a create past its deadline): dropped unsent, with no answer
	auto Withdrawn = [](const FRequest& Q) { return Q.Ticket.IsValid() && Q.Ticket->bWithdrawn; };
	Urgent.RemoveAll(Withdrawn);
	Background.RemoveAll(Withdrawn);
	TArray<FRequest>* Queue = Urgent.Num() ? &Urgent : Background.Num() ? &Background : nullptr;
	if (!Queue) return;
	if ((*Queue)[0].bGated && !Gate.TryAcquire(Now)) return;      // its token (and every 429 pause) first
	FRequest R = MoveTemp((*Queue)[0]);
	Queue->RemoveAt(0);
	if (R.bBearer && !AccI::IsApsApi(R.Url))
	{
		// the token never leaves developer.api.autodesk.com
		UE_LOG(LogCelestialAcc, Error, TEXT("ACC client: refused a bearer request to %s"), *AccI::HostOf(R.Url));
		FResponse Resp;
		Resp.Status = -2;
		if (R.Done) R.Done(Resp);
		return;
	}
	bBusy = true;
	if (!R.bBearer) { Dispatch(MoveTemp(R), FString()); return; }
	TWeakPtr<bool> Weak = Alive;
	const TSharedRef<FRequest> Held = MakeShared<FRequest>(MoveTemp(R));
	Deps.WithToken([this, Weak, Held](const FString& Token)
	{
		if (!Weak.IsValid()) return;
		if (Held->Ticket.IsValid() && Held->Ticket->bWithdrawn) { bBusy = false; return; }     // withdrawn while the token came
		if (Token.IsEmpty())
		{
			bBusy = false;
			FResponse Resp;
			Resp.Status = -1;      // signed out, or Autodesk refused the refresh
			if (Held->Done) Held->Done(Resp);
			return;
		}
		Dispatch(MoveTemp(*Held), Token);
	});
}

void FCelestialAccClient::Dispatch(FRequest Request, const FString& Token)
{
	const TSharedRef<IHttpRequest, ESPMode::ThreadSafe> Http = FHttpModule::Get().CreateRequest();
	Http->SetURL(Request.Url);
	Http->SetVerb(Request.Verb);
	Http->SetTimeout(Request.TimeoutSec);
	if (!Token.IsEmpty()) Http->SetHeader(TEXT("Authorization"), TEXT("Bearer ") + Token);
	if (!Request.ContentType.IsEmpty()) Http->SetHeader(TEXT("Content-Type"), Request.ContentType);
	if (Request.Body.Num() > 0) Http->SetContent(Request.Body);
	SentStamps.Add(FPlatformTime::Seconds());
	if (Request.Ticket.IsValid()) Request.Ticket->bSent = true;
	TWeakPtr<bool> Weak = Alive;
	const TSharedRef<FRequest> Held = MakeShared<FRequest>(MoveTemp(Request));
	Http->OnProcessRequestComplete().BindLambda([this, Weak, Held](FHttpRequestPtr, FHttpResponsePtr Resp, bool bOk)
	{
		if (!Weak.IsValid()) return;
		const int32 Code = bOk && Resp.IsValid() ? Resp->GetResponseCode() : 0;
		FString Text;
		TArray<uint8> Bytes;
		FString RetryAfter;
		if (Resp.IsValid())
		{
			if (Held->bBinary) Bytes = Resp->GetContent();
			else Text = Resp->GetContentAsString();
			RetryAfter = Resp->GetHeader(TEXT("Retry-After"));
		}
		Finish(MoveTemp(*Held), Code, MoveTemp(Text), MoveTemp(Bytes), RetryAfter);
	});
	Http->ProcessRequest();
}

void FCelestialAccClient::Finish(FRequest R, int32 Status, FString Text, TArray<uint8> Bytes, const FString& RetryAfter)
{
	const double Now = FPlatformTime::Seconds();
	bBusy = false;
	++R.Attempt;
	const bool bIdempotent = R.Verb == TEXT("GET") || R.Verb == TEXT("PUT");
	// a retried request goes back to the head of its own queue (the order of the sync and of a user action is kept)
	auto Requeue = [this](FRequest&& Again) { (Again.bUrgent ? Urgent : Background).Insert(MoveTemp(Again), 0); };
	if (Status == 429 && R.Attempt < AccI::MaxAttempts)
	{
		// the limit covers every Issues endpoint together: pause them all (a write was refused before it ran, so it may repeat)
		const double Ra = CelestialAcc::ParseRetryAfter(RetryAfter, FDateTime::UtcNow());
		const double Pause = R.bGated ? Gate.On429(Ra, Now, FMath::FRand()) : (Ra > 0.0 ? Ra : 30.0);
		if (!R.bGated) RetryAt = Now + Pause;
		UE_LOG(LogCelestialAcc, Warning, TEXT("ACC client: 429 on %s, pause %.0f s"), R.bBearer ? *AccI::PathOf(R.Url) : TEXT("(signed URL)"), Pause);
		if (R.Ticket.IsValid()) R.Ticket->bSent = false;      // refused before it ran
		Requeue(MoveTemp(R));
		return;
	}
	if ((Status == 0 || Status >= 500) && bIdempotent && R.Attempt < AccI::MaxAttempts)
	{
		++R.ServerErrors;
		const double Wait = FMath::Min(300.0, FMath::Pow(2.0, double(R.ServerErrors)));
		RetryAt = Now + Wait;
		UE_LOG(LogCelestialAcc, Warning, TEXT("ACC client: %s on %s, retry in %.0f s"), Status == 0 ? TEXT("no answer") : *FString::Printf(TEXT("HTTP %d"), Status),
			R.bBearer ? *AccI::PathOf(R.Url) : TEXT("(signed URL)"), Wait);
		Requeue(MoveTemp(R));
		return;
	}
	if (Status == 401 && R.bBearer)
	{
		// a fresh token refused as well (ACC not granting this app or user): stop rotating the session every sync
		if (!R.bRefreshed && Rejected401 < 2)
		{
			R.bRefreshed = true;
			++Rejected401;
			if (Deps.TokenRejected) Deps.TokenRejected();      // the next WithToken refreshes (single-use rotation in the session)
			if (R.Ticket.IsValid()) R.Ticket->bSent = false;      // refused before it ran
			Requeue(MoveTemp(R));
			return;
		}
		bAuthBroken = true;
	}
	if (Status >= 200 && Status < 300) Rejected401 = 0;
	if (R.bGated && Status >= 200 && Status < 300) Gate.OnSuccess();
	if (Status != 200 && Status != 201 && Status != 202 && Status != 204)
	{
		UE_LOG(LogCelestialAcc, Display, TEXT("ACC client: %s %s answered %d"), *R.Verb, R.bBearer ? *AccI::PathOf(R.Url) : TEXT("(signed URL)"), Status);
	}
	FResponse Resp;
	Resp.Status = Status;
	Resp.Text = MoveTemp(Text);
	Resp.Bytes = MoveTemp(Bytes);
	if (R.Done) R.Done(Resp);
}
