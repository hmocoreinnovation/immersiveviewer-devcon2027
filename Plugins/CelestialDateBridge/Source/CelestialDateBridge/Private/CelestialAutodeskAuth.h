#pragma once

#include "CoreMinimal.h"

/**
 * Autodesk sign-in for the shared viewer.
 *
 * Security model of this file:
 *  - APS app type "Desktop, Mobile, Single-Page App": Authorization Code + PKCE (S256), public client. There is NO client secret
 *    anywhere in the build, and 2-legged tokens are impossible for this app type by design.
 *  - The password and MFA code are typed into Autodesk's own sign-in page (the CEF panel or the system browser); this code only ever
 *    receives the authorization code on the registered loopback redirect, checks `state`, and exchanges it with the PKCE verifier.
 *  - Access token: memory only. Refresh token: memory plus ONE file encrypted with Windows DPAPI (CryptProtectData, current user,
 *    app entropy) - by design: it decrypts only for this Windows user on this PC.
 *    Rewritten on every rotation (APS refresh tokens are single-use), deleted on sign-out and on invalid_grant.
 *  - Never log, print, cache or send a token, code, verifier, password or cookie anywhere but developer.api.autodesk.com and
 *    Autodesk's userinfo endpoint (api.userprofile.autodesk.com). The loopback listener binds 127.0.0.1 only and lives for one
 *    sign-in.
 *  - Every token answer carries the session's generation: one that comes back after a sign-out or a new sign-in is dropped
 *    (its refresh token revoked), so a signed-out user never comes back and never lands under the next user's name.
 */
namespace CelestialAutodeskAuth
{
	// --- pure helpers (Tests/CelestialAutodeskAuthTests.cpp) -------------------------------------------------------------------
	/** RFC 4648 section 5 base64url without padding. */
	FString Base64Url(TConstArrayView<uint8> Bytes);
	/** SHA-256 (Windows BCrypt). Empty on failure. */
	TArray<uint8> Sha256(TConstArrayView<uint8> Bytes);
	/** Cryptographically random bytes (BCryptGenRandom). Empty on failure. */
	TArray<uint8> RandomBytes(int32 Num);
	/** A PKCE code verifier: 32 random bytes as base64url (43 characters, RFC 7636 section 4.1). */
	FString MakeVerifier();
	/** S256 code challenge of a verifier: base64url(SHA-256(ASCII(verifier))). */
	FString ChallengeS256(const FString& Verifier);
	/** application/x-www-form-urlencoded / query component encoding (unreserved characters kept, everything else %XX of UTF-8). */
	FString UrlEncode(const FString& In);

	struct FAuthorizeParams
	{
		FString ClientId;
		FString RedirectUri;
		FString Scope;
		FString State;
		FString Nonce;
		FString CodeChallenge;
		/** "login" for a fresh sign-in (a shared PC must never reuse a browser session silently). */
		FString Prompt = TEXT("login");
	};
	/** https://developer.api.autodesk.com/authentication/v2/authorize?response_type=code&... (S256). */
	FString BuildAuthorizeUrl(const FAuthorizeParams& P);

	struct FCallback
	{
		bool bMatched = false;   // the URL is our redirect (scheme, host, port and path)
		FString Code;
		FString State;
		FString Error;           // "access_denied" and friends, or empty
		FString ErrorDescription;
	};
	/** Parses a navigation / request URL against the registered redirect URI. Host "localhost" and "127.0.0.1" are the same. */
	FCallback ParseCallback(const FString& Url, const FString& RedirectUri);

	/** Constant-time compare (state check). */
	bool SecureEquals(const FString& A, const FString& B);

	/** Best effort: overwrite a string's characters before it is released. */
	void Wipe(FString& S);

	// --- DPAPI store ----------------------------------------------------------------------------------------------------------
	/** %LOCALAPPDATA%/LECG/ImmersiveViewer/autodesk-session.bin */
	FString SessionFilePath();
	/** CryptProtectData (current user) with the app entropy. Empty on failure. */
	TArray<uint8> Protect(const FString& Plain);
	/** CryptUnprotectData; false when the blob is not ours, tampered, or from another Windows user / PC. */
	bool Unprotect(TConstArrayView<uint8> Blob, FString& OutPlain);
	/** Writes the protected refresh token (atomic replace). */
	bool SaveRefreshToken(const FString& RefreshToken, const FString& Path);
	/** Reads and unprotects it; false (and the file left for DeleteSession) when missing or refused. */
	bool LoadRefreshToken(FString& OutRefreshToken, const FString& Path);
	/** Deletes the stored session, overwriting it first. */
	void DeleteSession(const FString& Path);

	// --- token endpoint bodies --------------------------------------------------------------------------------------------------
	FString TokenBodyForCode(const FString& ClientId, const FString& Code, const FString& RedirectUri, const FString& Verifier);
	FString TokenBodyForRefresh(const FString& ClientId, const FString& RefreshToken, const FString& Scope);

	struct FTokenResponse
	{
		bool bOk = false;
		FString AccessToken;
		FString RefreshToken;
		int32 ExpiresIn = 0;
		FString Error;            // OAuth "error" (invalid_grant ...) or "HTTP <n>"; never the body
	};
	/** Parses a token endpoint answer without ever copying the body into Error. */
	FTokenResponse ParseTokenResponse(int32 HttpStatus, const FString& Body);
}

/** Sign-in panel geometry, shared by the overlay (frame, header, keyboard) and the subsystem (the page widget). Slate units of
 *  the viewport widget. */
namespace CelestialSignIn
{
	constexpr float Margin = 28.f, HeaderH = 66.f, FooterH = 52.f, Inset = 10.f;
	/** The whole panel: right side, the Issues sidebar's height. x, y, w, h. */
	inline FVector4f FrameRect(FVector2f Size)
	{
		const float W = FMath::Clamp(Size.X * 0.36f, 460.f, 640.f);
		return FVector4f(Size.X - Margin - W, Margin, W, FMath::Max(200.f, Size.Y - 2.f * Margin - FooterH));
	}
	/** The page inside the frame, under the header. */
	inline FVector4f PageRect(FVector2f Size)
	{
		const FVector4f F = FrameRect(Size);
		return FVector4f(F.X + Inset, F.Y + HeaderH, F.Z - 2.f * Inset, FMath::Max(100.f, F.W - HeaderH - Inset));
	}
}

/**
 * One signed-in Autodesk user for the viewer process. Game thread only. Owned by UCelestialToolsSubsystem.
 * States: SignedOut -> (BeginSignIn) WaitingForUser -> (callback) Exchanging -> SignedIn; Resume() tries the stored session.
 */
class FCelestialAutodeskSession
{
public:
	enum class EState : uint8 { SignedOut, Resuming, WaitingForUser, Exchanging, SignedIn, Failed };

	struct FConfig
	{
		FString ClientId;
		FString RedirectUri = TEXT("http://localhost:47832/oauth/callback");
		int32 LoopbackPort = 47832;
		// account:read: the ACC Admin API's project users and companies (assignee / creator names, the "Assigned to" picker)
		FString Scope = TEXT("data:read data:write data:create user-profile:read account:read");
		bool bRemember = true;
		FString SessionFile;   // empty = CelestialAutodeskAuth::SessionFilePath()
	};

	explicit FCelestialAutodeskSession(const FConfig& InConfig);
	~FCelestialAutodeskSession();

	/** Starts a sign-in: new verifier/state/nonce; with bSystemBrowser also opens the loopback listener and the PC's browser.
	 *  Returns the authorize URL for the in-viewer panel. Only from SignedOut or Failed; otherwise returns "" and changes nothing
	 *  (a sign-in over a resuming, exchanging or live session would drop that session's answers). */
	FString BeginSignIn(bool bSystemBrowser);
	/** The panel calls this for every navigation; true = it was our redirect (the panel cancels the navigation). */
	bool HandleRedirect(const FString& Url);
	/** Cancels a pending sign-in (keeps a stored session untouched). */
	void CancelSignIn();
	/** Tries the DPAPI-stored refresh token once (viewer start). */
	void Resume();
	/** Revokes the refresh token, deletes the stored session, wipes memory. */
	void SignOut();

	/** A bearer token for developer.api.autodesk.com, refreshed when < 5 min are left. Calls back on the game thread; empty when
	 *  signed out or the refresh was refused (the state then says why). */
	void WithAccessToken(TFunction<void(const FString& Token)> Then);
	/** APS answered 401 to the current access token: the next WithAccessToken refreshes first. */
	void InvalidateAccessToken() { AccessExpiresAt = 0.0; }

	EState GetState() const { return State; }
	const FString& GetUserName() const { return UserName; }
	const FString& GetUserEmail() const { return UserEmail; }
	/** The user's Autodesk id (userinfo "sub"): ACC writes it as createdBy / assignedTo. Empty until the profile answered. */
	const FString& GetUserId() const { return UserId; }
	/** Short status line for the HUD; never contains a secret. */
	const FString& GetStatus() const { return Status; }
	bool IsConfigured() const { return !Config.ClientId.IsEmpty(); }
	/** lecg.Autodesk.Remember when the session was made: false = nothing of this sign-in (session, ACC cache) outlives the run. */
	bool Remembers() const { return Config.bRemember; }
	const FString& GetSessionFile() const { return Config.SessionFile; }

	void Tick();

private:
	void Exchange(const FString& Code);
	/** bWithScope false: the stored grant's own scope (a session from a build that asked for fewer scopes answers invalid_scope).
	 *  bReloaded: the token was just re-read from the session file (another viewer on this Windows account had rotated it). */
	void Refresh(TFunction<void(bool)> Done, bool bWithScope = true, bool bReloaded = false);
	void AcceptTokens(const CelestialAutodeskAuth::FTokenResponse& R);
	void FetchProfile();
	void StartListener();
	void StopListener();
	void Fail(const FString& Why);
	/** Best-effort revoke of a refresh token this session will never use (sign-out, or an answer dropped by Generation). */
	void Revoke(const FString& Token) const;
	void WipeTokens();
	/** Hands every waiting caller the token (or "" = none). The list is moved out first: a caller may ask again at once. */
	void AnswerWaiting(const FString& Token);
	void ClearUser();

	FConfig Config;
	EState State = EState::SignedOut;
	FString Status;
	FString Verifier, PendingState, Nonce;
	FString AccessToken, RefreshToken;
	double AccessExpiresAt = 0.0;   // FPlatformTime::Seconds()
	FString UserName, UserEmail, UserId;
	bool bRefreshing = false;
	uint32 Generation = 0;          // moves on sign-out, a new sign-in, a dead session and a reloaded one: older answers are dropped
	TArray<TFunction<void(const FString&)>> Waiting;

	class FLoopback;
	TUniquePtr<FLoopback> Loopback;
	/** HTTP callbacks hold a weak copy: a request finishing after the session is destroyed does nothing. */
	TSharedPtr<bool> AliveToken = MakeShared<bool>(true);
};
