#if WITH_DEV_AUTOMATION_TESTS

#include "CelestialAutodeskAuth.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

// The sign-in core's pure rules (CelestialAutodeskAuth.h; the viewer's design spec):
// PKCE S256 against the RFC 7636 appendix B vector, the authorize URL, redirect matching and the state check, token-response
// parsing that never copies a body into an error, and the DPAPI store on files under Saved/Automation (never the real session).

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCelestialAutodeskPkceTest, "CelestialDateBridge.AutodeskAuth.Pkce",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)
bool FCelestialAutodeskPkceTest::RunTest(const FString&)
{
	namespace A = CelestialAutodeskAuth;
	// RFC 7636 appendix B
	TestEqual(TEXT("RFC 7636 S256"), A::ChallengeS256(TEXT("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk")),
		FString(TEXT("E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM")));
	const uint8 Bytes[] = { 0xFB, 0xFF, 0xFE };
	TestEqual(TEXT("base64url alphabet, no padding"), A::Base64Url(Bytes), FString(TEXT("-__-")));
	const FString V1 = A::MakeVerifier(), V2 = A::MakeVerifier();
	TestEqual(TEXT("verifier is 43 characters"), V1.Len(), 43);
	TestNotEqual(TEXT("verifiers differ"), V1, V2);
	for (const TCHAR C : V1) TestTrue(TEXT("verifier charset"), FChar::IsAlnum(C) || C == TEXT('-') || C == TEXT('_'));
	TestEqual(TEXT("url encode"), A::UrlEncode(TEXT("a b/c:d@é")), FString(TEXT("a%20b%2Fc%3Ad%40%C3%A9")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCelestialAutodeskRedirectTest, "CelestialDateBridge.AutodeskAuth.Redirect",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)
bool FCelestialAutodeskRedirectTest::RunTest(const FString&)
{
	namespace A = CelestialAutodeskAuth;
	const FString Redirect = TEXT("http://localhost:47832/oauth/callback");
	A::FAuthorizeParams P;
	P.ClientId = TEXT("CLIENT");
	P.RedirectUri = Redirect;
	P.Scope = TEXT("data:read data:write");
	P.State = TEXT("S1");
	P.CodeChallenge = TEXT("CH");
	const FString Url = A::BuildAuthorizeUrl(P);
	TestTrue(TEXT("authorize endpoint"), Url.StartsWith(TEXT("https://developer.api.autodesk.com/authentication/v2/authorize?response_type=code")));
	TestTrue(TEXT("redirect encoded"), Url.Contains(TEXT("redirect_uri=http%3A%2F%2Flocalhost%3A47832%2Foauth%2Fcallback")));
	TestTrue(TEXT("S256"), Url.Contains(TEXT("code_challenge=CH&code_challenge_method=S256")));
	TestTrue(TEXT("always asks on a shared PC"), Url.Contains(TEXT("prompt=login")));
	TestFalse(TEXT("no secret in the URL"), Url.Contains(TEXT("client_secret")));

	A::FCallback C = A::ParseCallback(TEXT("http://localhost:47832/oauth/callback?code=abc%2B1&state=S1"), Redirect);
	TestTrue(TEXT("our redirect"), C.bMatched);
	TestEqual(TEXT("code decoded"), C.Code, FString(TEXT("abc+1")));
	TestEqual(TEXT("state"), C.State, FString(TEXT("S1")));
	TestTrue(TEXT("127.0.0.1 is localhost"), A::ParseCallback(TEXT("http://127.0.0.1:47832/oauth/callback?code=x&state=y"), Redirect).bMatched);
	TestFalse(TEXT("other port"), A::ParseCallback(TEXT("http://localhost:47833/oauth/callback?code=x"), Redirect).bMatched);
	TestFalse(TEXT("other path"), A::ParseCallback(TEXT("http://localhost:47832/oauth/callbackX?code=x"), Redirect).bMatched);
	TestFalse(TEXT("other host"), A::ParseCallback(TEXT("http://evil.example:47832/oauth/callback?code=x"), Redirect).bMatched);
	TestFalse(TEXT("userinfo trick"), A::ParseCallback(TEXT("http://localhost:47832@evil.example/oauth/callback?code=x"), Redirect).bMatched);
	TestFalse(TEXT("https is not http"), A::ParseCallback(TEXT("https://localhost:47832/oauth/callback?code=x"), Redirect).bMatched);
	C = A::ParseCallback(TEXT("http://localhost:47832/oauth/callback?error=access_denied&state=S1"), Redirect);
	TestEqual(TEXT("error passed"), C.Error, FString(TEXT("access_denied")));

	TestTrue(TEXT("state equal"), A::SecureEquals(TEXT("abc"), TEXT("abc")));
	TestFalse(TEXT("state differs"), A::SecureEquals(TEXT("abc"), TEXT("abd")));
	TestFalse(TEXT("length differs"), A::SecureEquals(TEXT("abc"), TEXT("abcd")));
	TestFalse(TEXT("empty never matches"), A::SecureEquals(TEXT(""), TEXT("")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCelestialAutodeskTokenTest, "CelestialDateBridge.AutodeskAuth.Token",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)
bool FCelestialAutodeskTokenTest::RunTest(const FString&)
{
	namespace A = CelestialAutodeskAuth;
	const FString Body = A::TokenBodyForCode(TEXT("CID"), TEXT("C0DE"), TEXT("http://localhost:47832/oauth/callback"), TEXT("VER"));
	TestTrue(TEXT("code grant"), Body.StartsWith(TEXT("grant_type=authorization_code&code=C0DE")));
	TestTrue(TEXT("verifier sent"), Body.Contains(TEXT("code_verifier=VER")));
	TestFalse(TEXT("public client: no secret"), Body.Contains(TEXT("client_secret")));
	TestFalse(TEXT("refresh: no secret"), A::TokenBodyForRefresh(TEXT("CID"), TEXT("R"), TEXT("data:read")).Contains(TEXT("client_secret")));

	A::FTokenResponse R = A::ParseTokenResponse(200, TEXT("{\"access_token\":\"AT\",\"refresh_token\":\"RT\",\"expires_in\":3599}"));
	TestTrue(TEXT("ok"), R.bOk);
	TestEqual(TEXT("refresh"), R.RefreshToken, FString(TEXT("RT")));
	TestEqual(TEXT("expires"), R.ExpiresIn, 3599);
	R = A::ParseTokenResponse(400, TEXT("{\"error\":\"invalid_grant\",\"error_description\":\"refresh token RT-SECRET is invalid\"}"));
	TestFalse(TEXT("refused"), R.bOk);
	TestEqual(TEXT("only the OAuth code"), R.Error, FString(TEXT("invalid_grant")));
	R = A::ParseTokenResponse(500, TEXT("<html>access_token=LEAK</html>"));
	TestEqual(TEXT("no body in the error"), R.Error, FString(TEXT("HTTP 500")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCelestialAutodeskStoreTest, "CelestialDateBridge.AutodeskAuth.Store",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)
bool FCelestialAutodeskStoreTest::RunTest(const FString&)
{
	namespace A = CelestialAutodeskAuth;
	const FString Path = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("Automation"), TEXT("AutodeskAuth"), TEXT("session-test.bin"));
	const FString Secret = TEXT("refresh-token-under-test-0123456789");
	TestTrue(TEXT("saved"), A::SaveRefreshToken(Secret, Path));
	TArray<uint8> Raw;
	FFileHelper::LoadFileToArray(Raw, *Path);
	FString AsText;
	FFileHelper::BufferToString(AsText, Raw.GetData(), Raw.Num());
	TestFalse(TEXT("the file never holds the token in clear"), AsText.Contains(TEXT("refresh-token-under-test")));
	FString Back;
	TestTrue(TEXT("loads for the same Windows user"), A::LoadRefreshToken(Back, Path));
	TestEqual(TEXT("round trip"), Back, Secret);
	if (Raw.Num() > 40)
	{
		Raw[Raw.Num() / 2] ^= 0x5A;
		FFileHelper::SaveArrayToFile(Raw, *Path);
		FString Tampered;
		TestFalse(TEXT("a tampered blob is refused"), A::LoadRefreshToken(Tampered, Path));
	}
	A::DeleteSession(Path);
	TestFalse(TEXT("deleted"), IFileManager::Get().FileExists(*Path));
	FString None;
	TestFalse(TEXT("missing file"), A::LoadRefreshToken(None, Path));
	return true;
}

#endif
