#include "CelestialAutodeskAuth.h"

#include "Common/TcpListener.h"
#include "Containers/Queue.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HttpModule.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "Interfaces/IPv4/IPv4Address.h"
#include "Interfaces/IPv4/IPv4Endpoint.h"
#include "Misc/Base64.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Sockets.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <bcrypt.h>
#include <dpapi.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogCelestialAutodesk, Log, All);

namespace
{
	const TCHAR* const AuthorizeEndpoint = TEXT("https://developer.api.autodesk.com/authentication/v2/authorize");
	const TCHAR* const TokenEndpoint = TEXT("https://developer.api.autodesk.com/authentication/v2/token");
	const TCHAR* const RevokeEndpoint = TEXT("https://developer.api.autodesk.com/authentication/v2/revoke");
	const TCHAR* const UserInfoEndpoint = TEXT("https://api.userprofile.autodesk.com/userinfo");
	// DPAPI optional entropy: binds the blob to this app as well as to the Windows user (not a secret by itself).
	const ANSICHAR* const DpapiEntropy = "LECG.ImmersiveViewer.AutodeskSession.v1";
	constexpr double RefreshMarginSec = 300.0;

	struct FUrlParts
	{
		FString Scheme, Host, Path, Query;
		int32 Port = 0;
	};

	bool SplitUrl(const FString& Url, FUrlParts& Out)
	{
		int32 SchemeEnd = Url.Find(TEXT("://"));
		if (SchemeEnd <= 0) return false;
		Out.Scheme = Url.Left(SchemeEnd).ToLower();
		FString Rest = Url.Mid(SchemeEnd + 3);
		int32 Hash = INDEX_NONE;
		if (Rest.FindChar(TEXT('#'), Hash)) Rest.LeftInline(Hash);
		int32 Q = INDEX_NONE;
		if (Rest.FindChar(TEXT('?'), Q)) { Out.Query = Rest.Mid(Q + 1); Rest.LeftInline(Q); }
		int32 Slash = INDEX_NONE;
		FString Authority = Rest;
		Out.Path = TEXT("/");
		if (Rest.FindChar(TEXT('/'), Slash)) { Authority = Rest.Left(Slash); Out.Path = Rest.Mid(Slash); }
		if (Authority.Contains(TEXT("@"))) return false;   // no userinfo in our redirect
		int32 Colon = INDEX_NONE;
		if (Authority.FindLastChar(TEXT(':'), Colon))
		{
			Out.Host = Authority.Left(Colon).ToLower();
			Out.Port = FCString::Atoi(*Authority.Mid(Colon + 1));
		}
		else
		{
			Out.Host = Authority.ToLower();
			Out.Port = Out.Scheme == TEXT("https") ? 443 : 80;
		}
		if (Out.Host == TEXT("127.0.0.1")) Out.Host = TEXT("localhost");
		return !Out.Host.IsEmpty();
	}

	FString UrlDecode(const FString& In)
	{
		TArray<uint8> Bytes;
		Bytes.Reserve(In.Len());
		for (int32 i = 0; i < In.Len(); ++i)
		{
			const TCHAR C = In[i];
			if (C == TEXT('+')) { Bytes.Add(' '); continue; }
			if (C == TEXT('%') && i + 2 < In.Len() && FChar::IsHexDigit(In[i + 1]) && FChar::IsHexDigit(In[i + 2]))
			{
				Bytes.Add(uint8(FParse::HexDigit(In[i + 1]) * 16 + FParse::HexDigit(In[i + 2])));
				i += 2;
				continue;
			}
			FTCHARToUTF8 U(&C, 1);
			Bytes.Append(reinterpret_cast<const uint8*>(U.Get()), U.Length());
		}
		Bytes.Add(0);
		return FString(UTF8_TO_TCHAR(reinterpret_cast<const ANSICHAR*>(Bytes.GetData())));
	}

	TMap<FString, FString> ParseQuery(const FString& Query)
	{
		TMap<FString, FString> Out;
		TArray<FString> Pairs;
		Query.ParseIntoArray(Pairs, TEXT("&"));
		for (const FString& Pair : Pairs)
		{
			FString K, V;
			if (!Pair.Split(TEXT("="), &K, &V)) K = Pair;
			Out.Add(UrlDecode(K), UrlDecode(V));
		}
		return Out;
	}

	TArray<uint8> Utf8Bytes(const FString& S)
	{
		FTCHARToUTF8 U(*S);
		return TArray<uint8>(reinterpret_cast<const uint8*>(U.Get()), U.Length());
	}
}

namespace CelestialAutodeskAuth
{
	FString Base64Url(TConstArrayView<uint8> Bytes)
	{
		FString B = FBase64::Encode(Bytes.GetData(), Bytes.Num());
		B.ReplaceCharInline(TEXT('+'), TEXT('-'));
		B.ReplaceCharInline(TEXT('/'), TEXT('_'));
		while (B.EndsWith(TEXT("="))) B.LeftChopInline(1);
		return B;
	}

	TArray<uint8> Sha256(TConstArrayView<uint8> Bytes)
	{
		TArray<uint8> Out;
#if PLATFORM_WINDOWS
		BCRYPT_ALG_HANDLE Alg = nullptr;
		BCRYPT_HASH_HANDLE Hash = nullptr;
		bool bOk = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&Alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0));
		bOk = bOk && BCRYPT_SUCCESS(BCryptCreateHash(Alg, &Hash, nullptr, 0, nullptr, 0, 0));
		bOk = bOk && BCRYPT_SUCCESS(BCryptHashData(Hash, const_cast<PUCHAR>(Bytes.GetData()), ULONG(Bytes.Num()), 0));
		if (bOk)
		{
			Out.SetNumZeroed(32);
			bOk = BCRYPT_SUCCESS(BCryptFinishHash(Hash, Out.GetData(), ULONG(Out.Num()), 0));
		}
		if (Hash) BCryptDestroyHash(Hash);
		if (Alg) BCryptCloseAlgorithmProvider(Alg, 0);
		if (!bOk) Out.Reset();
#endif
		return Out;
	}

	TArray<uint8> RandomBytes(int32 Num)
	{
		TArray<uint8> Out;
#if PLATFORM_WINDOWS
		Out.SetNumZeroed(Num);
		if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, Out.GetData(), ULONG(Num), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) Out.Reset();
#endif
		return Out;
	}

	FString MakeVerifier()
	{
		const TArray<uint8> R = RandomBytes(32);
		return R.Num() == 32 ? Base64Url(R) : FString();
	}

	FString ChallengeS256(const FString& Verifier)
	{
		const TArray<uint8> H = Sha256(Utf8Bytes(Verifier));
		return H.Num() == 32 ? Base64Url(H) : FString();
	}

	FString UrlEncode(const FString& In)
	{
		FString Out;
		for (const uint8 B : Utf8Bytes(In))
		{
			const bool bUnreserved = (B >= 'A' && B <= 'Z') || (B >= 'a' && B <= 'z') || (B >= '0' && B <= '9') || B == '-' || B == '.' || B == '_' || B == '~';
			if (bUnreserved) Out.AppendChar(TCHAR(B));
			else Out += FString::Printf(TEXT("%%%02X"), B);
		}
		return Out;
	}

	FString BuildAuthorizeUrl(const FAuthorizeParams& P)
	{
		FString U = FString(AuthorizeEndpoint) + TEXT("?response_type=code");
		U += TEXT("&client_id=") + UrlEncode(P.ClientId);
		U += TEXT("&redirect_uri=") + UrlEncode(P.RedirectUri);
		U += TEXT("&scope=") + UrlEncode(P.Scope);
		U += TEXT("&state=") + UrlEncode(P.State);
		if (!P.Nonce.IsEmpty()) U += TEXT("&nonce=") + UrlEncode(P.Nonce);
		U += TEXT("&code_challenge=") + UrlEncode(P.CodeChallenge) + TEXT("&code_challenge_method=S256");
		if (!P.Prompt.IsEmpty()) U += TEXT("&prompt=") + UrlEncode(P.Prompt);
		return U;
	}

	FCallback ParseCallback(const FString& Url, const FString& RedirectUri)
	{
		FCallback Out;
		FUrlParts A, R;
		if (!SplitUrl(Url, A) || !SplitUrl(RedirectUri, R)) return Out;
		if (A.Scheme != R.Scheme || A.Host != R.Host || A.Port != R.Port || A.Path != R.Path) return Out;
		Out.bMatched = true;
		const TMap<FString, FString> Q = ParseQuery(A.Query);
		if (const FString* V = Q.Find(TEXT("code"))) Out.Code = *V;
		if (const FString* V = Q.Find(TEXT("state"))) Out.State = *V;
		if (const FString* V = Q.Find(TEXT("error"))) Out.Error = *V;
		if (const FString* V = Q.Find(TEXT("error_description"))) Out.ErrorDescription = *V;
		return Out;
	}

	bool SecureEquals(const FString& A, const FString& B)
	{
		const TArray<uint8> X = Utf8Bytes(A), Y = Utf8Bytes(B);
		uint8 Diff = uint8(X.Num() != Y.Num());
		const int32 N = FMath::Min(X.Num(), Y.Num());
		for (int32 i = 0; i < N; ++i) Diff |= X[i] ^ Y[i];
		return Diff == 0 && !A.IsEmpty();
	}

	void Wipe(FString& S)
	{
		TArray<TCHAR, FString::AllocatorType>& Chars = S.GetCharArray();
		if (Chars.Num() > 0) FPlatformMemory::Memzero(Chars.GetData(), Chars.Num() * sizeof(TCHAR));
		S.Empty();
	}

	FString SessionFilePath()
	{
		FString Base = FPlatformMisc::GetEnvironmentVariable(TEXT("LOCALAPPDATA"));
		if (Base.IsEmpty()) Base = FString(FPlatformProcess::UserSettingsDir());
		return FPaths::Combine(Base, TEXT("LECG"), TEXT("ImmersiveViewer"), TEXT("autodesk-session.bin"));
	}

	TArray<uint8> Protect(const FString& Plain)
	{
		TArray<uint8> Out;
#if PLATFORM_WINDOWS
		TArray<uint8> In = Utf8Bytes(Plain);
		DATA_BLOB InBlob{ DWORD(In.Num()), In.GetData() };
		DATA_BLOB Entropy{ DWORD(FCStringAnsi::Strlen(DpapiEntropy)), reinterpret_cast<BYTE*>(const_cast<ANSICHAR*>(DpapiEntropy)) };
		DATA_BLOB OutBlob{ 0, nullptr };
		if (CryptProtectData(&InBlob, L"LECG Immersive Viewer", &Entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &OutBlob))
		{
			Out.Append(OutBlob.pbData, int32(OutBlob.cbData));
			LocalFree(OutBlob.pbData);
		}
		FPlatformMemory::Memzero(In.GetData(), In.Num());
#endif
		return Out;
	}

	bool Unprotect(TConstArrayView<uint8> Blob, FString& OutPlain)
	{
#if PLATFORM_WINDOWS
		DATA_BLOB InBlob{ DWORD(Blob.Num()), const_cast<BYTE*>(Blob.GetData()) };
		DATA_BLOB Entropy{ DWORD(FCStringAnsi::Strlen(DpapiEntropy)), reinterpret_cast<BYTE*>(const_cast<ANSICHAR*>(DpapiEntropy)) };
		DATA_BLOB OutBlob{ 0, nullptr };
		if (Blob.Num() == 0 || !CryptUnprotectData(&InBlob, nullptr, &Entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &OutBlob)) return false;
		TArray<uint8> Bytes(OutBlob.pbData, int32(OutBlob.cbData));
		FPlatformMemory::Memzero(OutBlob.pbData, OutBlob.cbData);
		LocalFree(OutBlob.pbData);
		Bytes.Add(0);
		OutPlain = FString(UTF8_TO_TCHAR(reinterpret_cast<const ANSICHAR*>(Bytes.GetData())));
		FPlatformMemory::Memzero(Bytes.GetData(), Bytes.Num());
		return !OutPlain.IsEmpty();
#else
		return false;
#endif
	}

	bool SaveRefreshToken(const FString& RefreshToken, const FString& Path)
	{
		const TArray<uint8> Blob = Protect(RefreshToken);
		if (Blob.Num() == 0) return false;
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true);
		const FString Tmp = Path + TEXT(".tmp");
		if (!FFileHelper::SaveArrayToFile(Blob, *Tmp)) return false;
		return IFileManager::Get().Move(*Path, *Tmp, true, true);
	}

	bool LoadRefreshToken(FString& OutRefreshToken, const FString& Path)
	{
		TArray<uint8> Blob;
		if (!FFileHelper::LoadFileToArray(Blob, *Path, FILEREAD_Silent)) return false;
		return Unprotect(Blob, OutRefreshToken);
	}

	void DeleteSession(const FString& Path)
	{
		const int64 Size = IFileManager::Get().FileSize(*Path);
		if (Size > 0)
		{
			TArray<uint8> Zero;
			Zero.SetNumZeroed(int32(FMath::Min<int64>(Size, 1 << 20)));
			FFileHelper::SaveArrayToFile(Zero, *Path);
		}
		IFileManager::Get().Delete(*Path, false, true, true);
		IFileManager::Get().Delete(*(Path + TEXT(".tmp")), false, true, true);
	}

	FString TokenBodyForCode(const FString& ClientId, const FString& Code, const FString& RedirectUri, const FString& Verifier)
	{
		return FString(TEXT("grant_type=authorization_code")) + TEXT("&code=") + UrlEncode(Code) + TEXT("&redirect_uri=") + UrlEncode(RedirectUri)
			+ TEXT("&code_verifier=") + UrlEncode(Verifier) + TEXT("&client_id=") + UrlEncode(ClientId);
	}

	FString TokenBodyForRefresh(const FString& ClientId, const FString& RefreshToken, const FString& Scope)
	{
		return FString(TEXT("grant_type=refresh_token")) + TEXT("&refresh_token=") + UrlEncode(RefreshToken) + TEXT("&client_id=") + UrlEncode(ClientId)
			+ (Scope.IsEmpty() ? FString() : TEXT("&scope=") + UrlEncode(Scope));
	}

	FTokenResponse ParseTokenResponse(int32 HttpStatus, const FString& Body)
	{
		FTokenResponse R;
		TSharedPtr<FJsonObject> J;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Body);
		const bool bJson = FJsonSerializer::Deserialize(Reader, J) && J.IsValid();
		if (HttpStatus >= 200 && HttpStatus < 300 && bJson && J->TryGetStringField(TEXT("access_token"), R.AccessToken) && !R.AccessToken.IsEmpty())
		{
			J->TryGetStringField(TEXT("refresh_token"), R.RefreshToken);
			double Exp = 0.0;
			R.ExpiresIn = J->TryGetNumberField(TEXT("expires_in"), Exp) ? int32(Exp) : 3600;
			R.bOk = true;
			return R;
		}
		FString Err;
		if (bJson && J->TryGetStringField(TEXT("error"), Err) && !Err.IsEmpty() && Err.Len() < 64) R.Error = Err;   // a short OAuth code only
		else R.Error = FString::Printf(TEXT("HTTP %d"), HttpStatus);
		return R;
	}
}

// --- loopback listener (system-browser sign-in only) -------------------------------------------------------------------------

class FCelestialAutodeskSession::FLoopback
{
public:
	FLoopback(int32 Port, const FString& InRedirectUri) : RedirectUri(InRedirectUri)
	{
		// 127.0.0.1 only: never reachable from another machine.
		const FIPv4Endpoint Endpoint(FIPv4Address(127, 0, 0, 1), uint16(Port));
		Listener = MakeUnique<FTcpListener>(Endpoint, FTimespan::FromMilliseconds(100), false);
		Listener->OnConnectionAccepted().BindRaw(this, &FLoopback::OnConnection);
	}
	~FLoopback() { if (Listener) Listener->Stop(); Listener.Reset(); }

	bool IsListening() const { return Listener.IsValid() && Listener->IsActive(); }
	bool Pop(FString& OutUrl) { return Urls.Dequeue(OutUrl); }

private:
	bool OnConnection(FSocket* Socket, const FIPv4Endpoint&)
	{
		// listener thread: read one request head (8 KB max), answer, close. The URL goes to the game thread untouched and unlogged.
		TArray<uint8> Buf;
		Buf.SetNumZeroed(8192);
		int32 Total = 0;
		const double Until = FPlatformTime::Seconds() + 3.0;
		while (Total < Buf.Num() - 1 && FPlatformTime::Seconds() < Until)
		{
			uint32 Pending = 0;
			if (!Socket->HasPendingData(Pending)) { FPlatformProcess::Sleep(0.01f); if (Total > 0 && FCStringAnsi::Strstr(reinterpret_cast<const ANSICHAR*>(Buf.GetData()), "\r\n")) break; continue; }
			int32 Read = 0;
			if (!Socket->Recv(Buf.GetData() + Total, Buf.Num() - 1 - Total, Read) || Read <= 0) break;
			Total += Read;
			if (FCStringAnsi::Strstr(reinterpret_cast<const ANSICHAR*>(Buf.GetData()), "\r\n")) break;
		}
		const FString Head = UTF8_TO_TCHAR(reinterpret_cast<const ANSICHAR*>(Buf.GetData()));
		FPlatformMemory::Memzero(Buf.GetData(), Buf.Num());
		FString Line, Unused, Method, Target;
		Head.Split(TEXT("\r\n"), &Line, &Unused);
		const bool bGet = Line.Split(TEXT(" "), &Method, &Target) && Method == TEXT("GET");
		Target.Split(TEXT(" "), &Target, &Unused);
		FString Html = TEXT("<!doctype html><meta charset=utf-8><title>Immersive Viewer</title><body style=\"font-family:sans-serif;background:#111;color:#eee\"><p>");
		if (bGet && CelestialAutodeskAuth::ParseCallback(TEXT("http://localhost") + PortSuffix() + Target, RedirectUri).bMatched)
		{
			Urls.Enqueue(TEXT("http://localhost") + PortSuffix() + Target);
			Html += TEXT("Signed in. You can close this tab and go back to the Immersive Viewer.");
		}
		else
		{
			Html += TEXT("Nothing here.");
		}
		Html += TEXT("</p></body>");
		const FTCHARToUTF8 Body(*Html);
		const FString Resp = FString::Printf(TEXT("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nReferrer-Policy: no-referrer\r\nConnection: close\r\nContent-Length: %d\r\n\r\n"), Body.Length());
		const FTCHARToUTF8 RespHead(*Resp);
		int32 Sent = 0;
		Socket->Send(reinterpret_cast<const uint8*>(RespHead.Get()), RespHead.Length(), Sent);
		Socket->Send(reinterpret_cast<const uint8*>(Body.Get()), Body.Length(), Sent);
		Socket->Close();
		ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->DestroySocket(Socket);
		return true;
	}
	FString PortSuffix() const
	{
		const int32 Colon = RedirectUri.Find(TEXT(":"), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
		const int32 Slash = RedirectUri.Find(TEXT("/"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Colon);
		return Colon > 6 && Slash > Colon ? RedirectUri.Mid(Colon, Slash - Colon) : FString();
	}

	FString RedirectUri;
	TUniquePtr<FTcpListener> Listener;
	TQueue<FString, EQueueMode::Mpsc> Urls;
};

// --- session -------------------------------------------------------------------------------------------------------------------

FCelestialAutodeskSession::FCelestialAutodeskSession(const FConfig& InConfig) : Config(InConfig)
{
	if (Config.SessionFile.IsEmpty()) Config.SessionFile = CelestialAutodeskAuth::SessionFilePath();
	Status = IsConfigured() ? TEXT("SIGN IN WITH AUTODESK") : TEXT("AUTODESK SIGN-IN NOT CONFIGURED");
}

FCelestialAutodeskSession::~FCelestialAutodeskSession()
{
	StopListener();
	WipeTokens();
	CelestialAutodeskAuth::Wipe(Verifier);
}

FString FCelestialAutodeskSession::BeginSignIn(bool bSystemBrowser)
{
	namespace A = CelestialAutodeskAuth;
	if (!IsConfigured()) { Fail(TEXT("AUTODESK SIGN-IN NOT CONFIGURED")); return FString(); }
	// only from signed out or a failed attempt: over a resuming, exchanging or live session the Generation bump below would drop
	// that session's answers and leave its waiters (and bRefreshing) hanging. The caller shows the current status instead
	if (State != EState::SignedOut && State != EState::Failed) return FString();
	A::Wipe(Verifier);
	++Generation;
	// nothing of an earlier session comes along (a stored login kept after a network failure stays on disk for the next start)
	bRefreshing = false;
	WipeTokens();
	ClearUser();
	AnswerWaiting(FString());
	Verifier = A::MakeVerifier();
	PendingState = A::Base64Url(A::RandomBytes(16));
	Nonce = A::Base64Url(A::RandomBytes(16));
	if (Verifier.IsEmpty() || PendingState.IsEmpty()) { Fail(TEXT("SIGN-IN UNAVAILABLE (NO SECURE RANDOM)")); return FString(); }
	A::FAuthorizeParams P;
	P.ClientId = Config.ClientId;
	P.RedirectUri = Config.RedirectUri;
	P.Scope = Config.Scope;
	P.State = PendingState;
	P.Nonce = Nonce;
	P.CodeChallenge = A::ChallengeS256(Verifier);
	const FString Url = A::BuildAuthorizeUrl(P);
	State = EState::WaitingForUser;
	Status = TEXT("SIGN IN ON THE AUTODESK PAGE");
	if (bSystemBrowser)
	{
		StartListener();
		FPlatformProcess::LaunchURL(*Url, nullptr, nullptr);
		Status = TEXT("SIGN IN IN YOUR BROWSER, THEN COME BACK");
	}
	return Url;
}

bool FCelestialAutodeskSession::HandleRedirect(const FString& Url)
{
	namespace A = CelestialAutodeskAuth;
	const A::FCallback C = A::ParseCallback(Url, Config.RedirectUri);
	if (!C.bMatched) return false;
	if (State != EState::WaitingForUser) return true;   // ours, but nothing pending: swallow it
	StopListener();
	if (!C.Error.IsEmpty())
	{
		Fail(C.Error == TEXT("access_denied") ? TEXT("PERMISSION NOT GIVEN") : TEXT("AUTODESK REFUSED THE SIGN-IN"));
		return true;
	}
	if (!A::SecureEquals(C.State, PendingState) || C.Code.IsEmpty())
	{
		Fail(TEXT("SIGN-IN REJECTED (STATE MISMATCH)"));
		return true;
	}
	PendingState.Empty();
	Exchange(C.Code);
	return true;
}

void FCelestialAutodeskSession::CancelSignIn()
{
	if (State == EState::WaitingForUser || State == EState::Exchanging)
	{
		StopListener();
		CelestialAutodeskAuth::Wipe(Verifier);
		PendingState.Empty();
		State = RefreshToken.IsEmpty() ? EState::SignedOut : EState::SignedIn;
		Status = State == EState::SignedIn ? FString::Printf(TEXT("SIGNED IN AS %s"), *UserName.ToUpper()) : FString(TEXT("SIGN IN WITH AUTODESK"));
	}
}

void FCelestialAutodeskSession::Resume()
{
	if (!IsConfigured() || !Config.bRemember || State != EState::SignedOut) return;
	FString Stored;
	if (!CelestialAutodeskAuth::LoadRefreshToken(Stored, Config.SessionFile))
	{
		// missing, or refused: another Windows user / another PC / tampered. Nothing to resume.
		if (IFileManager::Get().FileExists(*Config.SessionFile)) CelestialAutodeskAuth::DeleteSession(Config.SessionFile);
		return;
	}
	RefreshToken = MoveTemp(Stored);
	State = EState::Resuming;
	Status = TEXT("SIGNING IN...");
	Refresh([this](bool bOk) { if (!bOk && State == EState::Resuming) { State = EState::SignedOut; Status = TEXT("SIGN IN WITH AUTODESK"); } });
}

void FCelestialAutodeskSession::SignOut()
{
	Revoke(RefreshToken);
	CancelSignIn();
	++Generation;                   // a refresh still in flight must not bring this user back (its answer is dropped)
	bRefreshing = false;
	CelestialAutodeskAuth::DeleteSession(Config.SessionFile);
	WipeTokens();
	ClearUser();
	State = EState::SignedOut;
	Status = TEXT("SIGNED OUT");
	AnswerWaiting(FString());
}

void FCelestialAutodeskSession::Revoke(const FString& Token) const
{
	if (Token.IsEmpty() || !IsConfigured()) return;
	// best effort; the request owns its copy of the body, nothing waits for it
	const TSharedRef<IHttpRequest, ESPMode::ThreadSafe> Req = FHttpModule::Get().CreateRequest();
	Req->SetURL(RevokeEndpoint);
	Req->SetVerb(TEXT("POST"));
	Req->SetHeader(TEXT("Content-Type"), TEXT("application/x-www-form-urlencoded"));
	Req->SetContentAsString(FString(TEXT("token=")) + CelestialAutodeskAuth::UrlEncode(Token) + TEXT("&token_type_hint=refresh_token&client_id=")
		+ CelestialAutodeskAuth::UrlEncode(Config.ClientId));
	Req->ProcessRequest();
}

void FCelestialAutodeskSession::AnswerWaiting(const FString& Token)
{
	TArray<TFunction<void(const FString&)>> Run = MoveTemp(Waiting);
	Waiting.Reset();
	for (TFunction<void(const FString&)>& W : Run) W(Token);
}

void FCelestialAutodeskSession::ClearUser()
{
	UserName.Empty();
	UserEmail.Empty();
	UserId.Empty();
}

void FCelestialAutodeskSession::WithAccessToken(TFunction<void(const FString& Token)> Then)
{
	if (State != EState::SignedIn && State != EState::Resuming) { Then(FString()); return; }
	if (!AccessToken.IsEmpty() && FPlatformTime::Seconds() < AccessExpiresAt - RefreshMarginSec) { Then(AccessToken); return; }
	Waiting.Add(MoveTemp(Then));
	if (!bRefreshing) Refresh(nullptr);
}

void FCelestialAutodeskSession::Tick()
{
	if (Loopback)
	{
		FString Url;
		while (Loopback && Loopback->Pop(Url))
		{
			HandleRedirect(Url);
			CelestialAutodeskAuth::Wipe(Url);
		}
	}
}

void FCelestialAutodeskSession::Exchange(const FString& Code)
{
	State = EState::Exchanging;
	Status = TEXT("SIGNING IN...");
	const TSharedRef<IHttpRequest, ESPMode::ThreadSafe> Req = FHttpModule::Get().CreateRequest();
	Req->SetURL(TokenEndpoint);
	Req->SetVerb(TEXT("POST"));
	Req->SetHeader(TEXT("Content-Type"), TEXT("application/x-www-form-urlencoded"));
	Req->SetContentAsString(CelestialAutodeskAuth::TokenBodyForCode(Config.ClientId, Code, Config.RedirectUri, Verifier));
	CelestialAutodeskAuth::Wipe(Verifier);
	Req->OnProcessRequestComplete().BindLambda([this, Gen = Generation, Alive = TWeakPtr<bool>(AliveToken)](FHttpRequestPtr, FHttpResponsePtr Resp, bool bOk)
	{
		if (!Alive.IsValid()) return;      // session gone
		CelestialAutodeskAuth::FTokenResponse R = CelestialAutodeskAuth::ParseTokenResponse(bOk && Resp ? Resp->GetResponseCode() : 0,
			bOk && Resp ? Resp->GetContentAsString() : FString());
		if (State != EState::Exchanging || Gen != Generation)
		{
			// cancelled or signed out while the code was on its way: this login is never used, its refresh token is revoked
			if (R.bOk) Revoke(R.RefreshToken);
			CelestialAutodeskAuth::Wipe(R.AccessToken);
			CelestialAutodeskAuth::Wipe(R.RefreshToken);
			return;
		}
		if (!R.bOk) { Fail(TEXT("SIGN-IN FAILED (") + R.Error + TEXT(")")); return; }
		AcceptTokens(R);
		CelestialAutodeskAuth::Wipe(R.AccessToken);
		CelestialAutodeskAuth::Wipe(R.RefreshToken);
	});
	Req->ProcessRequest();
}

void FCelestialAutodeskSession::Refresh(TFunction<void(bool)> Done, bool bWithScope, bool bReloaded)
{
	if (RefreshToken.IsEmpty()) { bRefreshing = false; AnswerWaiting(FString()); if (Done) Done(false); return; }
	bRefreshing = true;
	const TSharedRef<IHttpRequest, ESPMode::ThreadSafe> Req = FHttpModule::Get().CreateRequest();
	Req->SetURL(TokenEndpoint);
	Req->SetVerb(TEXT("POST"));
	Req->SetHeader(TEXT("Content-Type"), TEXT("application/x-www-form-urlencoded"));
	Req->SetContentAsString(CelestialAutodeskAuth::TokenBodyForRefresh(Config.ClientId, RefreshToken, bWithScope ? Config.Scope : FString()));
	Req->OnProcessRequestComplete().BindLambda([this, Done, bWithScope, bReloaded, Gen = Generation, Alive = TWeakPtr<bool>(AliveToken)](FHttpRequestPtr, FHttpResponsePtr Resp, bool bOk)
	{
		if (!Alive.IsValid()) return;
		const int32 Code = bOk && Resp ? Resp->GetResponseCode() : 0;
		CelestialAutodeskAuth::FTokenResponse R = CelestialAutodeskAuth::ParseTokenResponse(Code, bOk && Resp ? Resp->GetContentAsString() : FString());
		if (Gen != Generation)
		{
			// signed out (or the session died) while this was on its way: never accept it; its new refresh token is revoked
			if (R.bOk) Revoke(R.RefreshToken);
			CelestialAutodeskAuth::Wipe(R.AccessToken);
			CelestialAutodeskAuth::Wipe(R.RefreshToken);
			return;
		}
		bRefreshing = false;
		if (R.bOk)
		{
			AcceptTokens(R);
			CelestialAutodeskAuth::Wipe(R.AccessToken);
			CelestialAutodeskAuth::Wipe(R.RefreshToken);
			if (Done) Done(true);
			return;
		}
		if (bWithScope && R.Error == TEXT("invalid_scope"))
		{
			// a session granted with fewer scopes (an earlier build): keep it on its own grant; the next sign-in asks for the rest.
			// A refused refresh does not rotate the token, so the same one goes again
			UE_LOG(LogCelestialAutodesk, Log, TEXT("Autodesk session: refresh on the stored grant's scope (invalid_scope)"));
			Refresh(Done, false, bReloaded);
			return;
		}
		if (R.Error == TEXT("invalid_grant") || Code == 400 || Code == 401)
		{
			// single-use rotation across processes: a second viewer on this Windows account (or a test run) may have rotated the
			// stored session since this one read it. Its newer token is in the file: take it and try once before forgetting
			FString OnDisk;
			if (!bReloaded && Config.bRemember && CelestialAutodeskAuth::LoadRefreshToken(OnDisk, Config.SessionFile) && !CelestialAutodeskAuth::SecureEquals(OnDisk, RefreshToken))
			{
				CelestialAutodeskAuth::Wipe(RefreshToken);
				RefreshToken = MoveTemp(OnDisk);
				// it may be another user's session: whose it is comes from its own profile again, and an answer still on its way
				// for the earlier one (its profile) is dropped. The ACC client sees the user go and starts over (TickAccClient)
				++Generation;
				ClearUser();
				CelestialAutodeskAuth::Wipe(AccessToken);     // the earlier session's: every caller now waits for the reloaded one's
				AccessExpiresAt = 0.0;
				UE_LOG(LogCelestialAutodesk, Log, TEXT("Autodesk session: the stored session was rotated by another viewer; using it"));
				Refresh(Done, bWithScope, true);
				return;
			}
			CelestialAutodeskAuth::Wipe(OnDisk);
			// the stored login is dead (revoked, expired, used elsewhere): forget it and ask again
			CelestialAutodeskAuth::DeleteSession(Config.SessionFile);
			WipeTokens();
			ClearUser();
			++Generation;
			State = EState::SignedOut;
			Status = TEXT("SIGN IN AGAIN");
		}
		else
		{
			Status = TEXT("AUTODESK UNREACHABLE (") + R.Error + TEXT(")");
		}
		AnswerWaiting(FString());
		if (Done) Done(false);
	});
	Req->ProcessRequest();
}

void FCelestialAutodeskSession::AcceptTokens(const CelestialAutodeskAuth::FTokenResponse& R)
{
	CelestialAutodeskAuth::Wipe(AccessToken);
	AccessToken = R.AccessToken;
	AccessExpiresAt = FPlatformTime::Seconds() + FMath::Max(60, R.ExpiresIn);
	if (!R.RefreshToken.IsEmpty())
	{
		CelestialAutodeskAuth::Wipe(RefreshToken);
		RefreshToken = R.RefreshToken;
		// single-use rotation: the stored copy must follow every refresh, or the next start fails with invalid_grant
		if (Config.bRemember && !CelestialAutodeskAuth::SaveRefreshToken(RefreshToken, Config.SessionFile))
		{
			UE_LOG(LogCelestialAutodesk, Warning, TEXT("Autodesk session could not be stored (DPAPI); this sign-in lasts until exit."));
		}
	}
	const bool bWasSignedIn = State == EState::SignedIn;
	if (!bWasSignedIn) ClearUser();      // a new login (code exchange or resume): whose it is comes from its own profile only
	State = EState::SignedIn;
	if (!bWasSignedIn || UserName.IsEmpty() || UserId.IsEmpty()) FetchProfile();
	Status = UserName.IsEmpty() ? FString(TEXT("SIGNED IN")) : FString::Printf(TEXT("SIGNED IN AS %s"), *UserName.ToUpper());
	AnswerWaiting(AccessToken);
}

void FCelestialAutodeskSession::FetchProfile()
{
	const TSharedRef<IHttpRequest, ESPMode::ThreadSafe> Req = FHttpModule::Get().CreateRequest();
	Req->SetURL(UserInfoEndpoint);
	Req->SetVerb(TEXT("GET"));
	Req->SetHeader(TEXT("Authorization"), TEXT("Bearer ") + AccessToken);
	Req->OnProcessRequestComplete().BindLambda([this, Gen = Generation, Alive = TWeakPtr<bool>(AliveToken)](FHttpRequestPtr, FHttpResponsePtr Resp, bool bOk)
	{
		if (!Alive.IsValid() || Gen != Generation || !bOk || !Resp || Resp->GetResponseCode() != 200 || State != EState::SignedIn) return;
		TSharedPtr<FJsonObject> J;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Resp->GetContentAsString());
		if (!FJsonSerializer::Deserialize(Reader, J) || !J.IsValid()) return;
		J->TryGetStringField(TEXT("name"), UserName);
		J->TryGetStringField(TEXT("email"), UserEmail);
		J->TryGetStringField(TEXT("sub"), UserId);
		if (UserName.IsEmpty())
		{
			// never the email as a name: the name goes on screen and into status lines
			FString Given, Family;
			J->TryGetStringField(TEXT("given_name"), Given);
			J->TryGetStringField(TEXT("family_name"), Family);
			UserName = (Given + TEXT(" ") + Family).TrimStartAndEnd();
		}
		Status = UserName.IsEmpty() ? FString(TEXT("SIGNED IN")) : FString::Printf(TEXT("SIGNED IN AS %s"), *UserName.ToUpper());
	});
	Req->ProcessRequest();
}

void FCelestialAutodeskSession::StartListener()
{
	StopListener();
	Loopback = MakeUnique<FLoopback>(Config.LoopbackPort, Config.RedirectUri);
	if (!Loopback->IsListening()) UE_LOG(LogCelestialAutodesk, Warning, TEXT("Sign-in callback port %d is busy; use the in-viewer sign-in."), Config.LoopbackPort);
}

void FCelestialAutodeskSession::StopListener()
{
	Loopback.Reset();
}

void FCelestialAutodeskSession::Fail(const FString& Why)
{
	StopListener();
	CelestialAutodeskAuth::Wipe(Verifier);
	PendingState.Empty();
	State = RefreshToken.IsEmpty() ? EState::Failed : EState::SignedIn;
	Status = Why;
	UE_LOG(LogCelestialAutodesk, Log, TEXT("Autodesk sign-in: %s"), *Why);   // a status phrase only, never a token or code
}

void FCelestialAutodeskSession::WipeTokens()
{
	CelestialAutodeskAuth::Wipe(AccessToken);
	CelestialAutodeskAuth::Wipe(RefreshToken);
	AccessExpiresAt = 0.0;
}
