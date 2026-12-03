// Autodesk sign-in inside the viewer, fully usable with the DualSense
// (see the viewer's design spec, section 3).
//
// Autodesk's own sign-in page (and the company's SSO page) runs in a CEF view on the right, in an in-memory browser context. The pad
// keyboard types into it in secure entry (CelestialTextEntry: no buffer, no echo, no log); a small script in the page reports only
// when a text field gains or loses focus, so the keyboard opens by itself. The viewer never sees the password as data: it gets the
// authorization code from the redirect (CelestialAutodeskAuth.cpp, PKCE, no client secret) and the page closes.
//
// Pad: D-pad up / down move through the page's fields and buttons (Tab), the left stick moves a pointer, Cross clicks (or presses
// Enter on the focused element), R2 Enter, the right stick scrolls, Triangle opens the keyboard by hand, Circle cancels the sign-in,
// Options the menu. Keyboard and mouse reach the page directly. Captures (lecg.Shot, lecg.Record) are refused while it is open.

#include "CelestialToolsSubsystem.h"
#include "CelestialAccClient.h"
#include "CelestialAutodeskAuth.h"
#include "CelestialDualSense.h"
#include "LECGCVar.h"

#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"

#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "GameFramework/PlayerController.h"
#include "IWebBrowserCookieManager.h"
#include "IWebBrowserSingleton.h"
#include "IWebBrowserWindow.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "SWebBrowserView.h"
#include "WebBrowserModule.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SOverlay.h"
#include "Widgets/SWindow.h"

DEFINE_LOG_CATEGORY_STATIC(LogCelestialSignIn, Log, All);

namespace
{
	// The "Immersive Viewer" APS app: type Desktop, Mobile, Single-Page App - a public client (PKCE), so this id is
	// public by design and there is no secret anywhere. Callback http://localhost:47832/oauth/callback; ACC Custom Integration on.
	LECG_CVAR(FString, CVarAutodeskClientId, TEXT("lecg.Autodesk.ClientId"), TEXT(""),
		TEXT("Client id of the viewer's APS app (type Desktop, Mobile, Single-Page App; PKCE, no secret). Empty: Autodesk sign-in off"));
	LECG_CVAR(int32, CVarAutodeskRemember, TEXT("lecg.Autodesk.Remember"), 1,
		TEXT("1: keep the sign-in for the next start, encrypted with Windows DPAPI for this Windows user on this PC. 0: memory only"));
	LECG_CVAR(int32, CVarAutodeskPort, TEXT("lecg.Autodesk.Port"), 47832, TEXT("Loopback port of the registered sign-in redirect (http://localhost:<port>/oauth/callback)"));

	const TCHAR* const ContextId = TEXT("lecg-autodesk-signin");

	// Reports text-field focus only - never a value. Runs on every page load of the sign-in panel.
	const TCHAR* const FocusScript = TEXT(
		"(function(){if(window.__lecgSignIn)return;window.__lecgSignIn=1;"
		"function k(e){if(!e||!e.tagName)return '';var n=e.tagName.toLowerCase();if(n=='textarea')return 'text';if(n!='input')return '';"
		"var t=(e.type||'text').toLowerCase();if(t=='password')return 'password';"
		"return ['text','email','tel','number','search','url'].indexOf(t)>=0?'text':'';}"
		"document.addEventListener('focusin',function(e){var f=k(e.target);if(f)console.log('__lecg:kbd:'+f);},true);"
		"document.addEventListener('focusout',function(e){if(k(e.target))console.log('__lecg:kbd:off');},true);"
		"var f=k(document.activeElement);if(f)console.log('__lecg:kbd:'+f);})();");

	struct FPanel
	{
		TWeakObjectPtr<const UObject> Owner;
		TSharedPtr<SWidget> Root;
		TSharedPtr<SWebBrowserView> Browser;
		TWeakObjectPtr<UGameViewportClient> Viewport;
		uint64 OpenedFrame = 0;
		bool bSystemBrowser = false;
		bool bUnregisterContext = false;
		double KeyboardClosedAt = 0.0;
		double FieldOffAt = 0.0;         // the page's last text field lost the focus (or the page went): the keyboard waits 0.6 s for another
		FString PageTitle;               // the page's title (status line and tests; never a secret)   // a focus report right after Circle closed the keyboard does not reopen it
		float LastDt = 1.f / 60.f;
	};

	FPanel& Panel(const UObject* Owner)
	{
		static FPanel P;
		if (P.Owner.Get() != Owner && !P.Browser.IsValid())
		{
			P = FPanel();
			P.Owner = Owner;
		}
		return P;
	}

	// one session for the whole process: levels come and go (world subsystems with them), the user stays signed in
	TUniquePtr<FCelestialAutodeskSession>& SessionPtr()
	{
		static TUniquePtr<FCelestialAutodeskSession> S;
		return S;
	}

	// the signed-in user's ACC client (phase B): process-wide as the session, gone with the sign-out
	TUniquePtr<FCelestialAccClient>& AccClientPtr()
	{
		static TUniquePtr<FCelestialAccClient> C;
		return C;
	}

	/** <LOCALAPPDATA>/LECG/ImmersiveViewer/IssuesCache: the client's snapshot and images per ACC project (no secret, no email). */
	FString AccCacheRoot()
	{
		return FPaths::Combine(FPaths::GetPath(CelestialAutodeskAuth::SessionFilePath()), TEXT("IssuesCache"));
	}

	bool GCaptureBlocked = false;
	// scripted test page (lecg.SignIn testpage, -LECGScript runs only, never in Shipping): a local page with an email and a password
	// field instead of Autodesk's, so the pad keyboard's typing can be proven and recorded without any real credential
	bool GTestPage = false;
	FString GTestUrl;

	FString WriteTestPage(const FString& RedirectUri)
	{
		const FString Dir = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("Automation"), TEXT("SignInTest"));
		const FString Html = FString(TEXT(
			"<!doctype html><meta charset=utf-8><title>Sign-in test</title>"
			"<body style='font-family:sans-serif;background:#fff;color:#111;padding:28px'>"
			"<h2>Sign-in test page</h2><p>Scripted test only: no Autodesk, no real credential.</p>"
			"<form onsubmit='return false'><p><label>Email<br><input id=e type=email autofocus style='font-size:18px;width:90%'></label></p>"
			"<p id=pp style='display:none'><label>Password<br><input id=p type=password style='font-size:18px;width:90%'></label></p></form>"
			// an Allow step with no text field, like Autodesk's consent page: the keyboard must go by itself and the pad pointer click it
			//. It sits across the pointer's start (half width, 40 % height)
			"<div id=al style='display:none;position:fixed;left:0;right:0;top:30%;height:22%;text-align:center'>"
			"<p>The Immersive Viewer test would like to use your account.</p><button id=ab style='font-size:22px;width:70%;height:60%'>Allow</button></div>"
			"<script>var q=new URLSearchParams(location.search);"
			"document.getElementById('e').addEventListener('keydown',function(ev){if(ev.key=='Enter'){document.getElementById('pp').style.display='';document.getElementById('p').focus();}});"
			"document.getElementById('p').addEventListener('keydown',function(ev){if(ev.key=='Enter'){"
			"var ev=document.getElementById('e').value,pv=document.getElementById('p').value,ok=ev==q.get('e')&&pv==q.get('p');"
			"console.log('__lecg:test:'+(ok?'match':'mismatch')+' email=['+ev+'] password=['+pv+']');"
			"document.forms[0].style.display='none';if(document.activeElement)document.activeElement.blur();document.getElementById('al').style.display='';}});"
			"document.getElementById('ab').addEventListener('click',function(){console.log('__lecg:test:allow clicked');"
			"setTimeout(function(){location.href='")) + RedirectUri + TEXT("?error=test_done';},400);});</script></body>");
		const FString File = FPaths::Combine(Dir, TEXT("index.html"));
		FFileHelper::SaveStringToFile(Html, *File, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		return FString(TEXT("file:///")) + FPaths::ConvertRelativePathToFull(File).Replace(TEXT("\\"), TEXT("/"));
	}

	FModifierKeysState Mods(bool bShift, bool bCtrl)
	{
		return FModifierKeysState(bShift, false, bCtrl, false, false, false, false, false, false);
	}

	/** The page has keyboard focus: Slate routes the injected events to it like a typed key. */
	void FocusPage(const TSharedPtr<SWebBrowserView>& B)
	{
		if (!B.IsValid() || !FSlateApplication::IsInitialized()) return;
		B->SetBrowserKeyboardFocus();
		FSlateApplication::Get().SetKeyboardFocus(B, EFocusCause::SetDirectly);
	}

	void SendChar(const TSharedPtr<SWebBrowserView>& B, TCHAR C)
	{
		if (!B.IsValid() || !FSlateApplication::IsInitialized()) return;
		FocusPage(B);
		FSlateApplication::Get().ProcessKeyCharEvent(FCharacterEvent(C, FModifierKeysState(), 0, false));
	}

	void SendKey(const TSharedPtr<SWebBrowserView>& B, FName KeyName, bool bCtrl, bool bShift = false)
	{
		if (!B.IsValid() || !FSlateApplication::IsInitialized()) return;
		struct FMap { FKey Key; uint32 Vk; TCHAR Char; };
		const FMap Map[] = {
			{ EKeys::BackSpace, 0x08, 0 }, { EKeys::Tab, 0x09, 0 }, { EKeys::Enter, 0x0D, TCHAR(13) }, { EKeys::Left, 0x25, 0 },
			{ EKeys::Up, 0x26, 0 }, { EKeys::Right, 0x27, 0 }, { EKeys::Down, 0x28, 0 }, { EKeys::Delete, 0x2E, 0 },
			{ EKeys::Home, 0x24, 0 }, { EKeys::End, 0x23, 0 }, { EKeys::A, 0x41, 0 } };
		for (const FMap& M : Map)
		{
			if (M.Key.GetFName() != KeyName) continue;
			FocusPage(B);
			FSlateApplication& S = FSlateApplication::Get();
			const FModifierKeysState Mod = Mods(bShift, bCtrl);
			S.ProcessKeyDownEvent(FKeyEvent(M.Key, Mod, 0, false, M.Char, M.Vk));
			if (M.Char) S.ProcessKeyCharEvent(FCharacterEvent(M.Char, Mod, 0, false));
			S.ProcessKeyUpEvent(FKeyEvent(M.Key, Mod, 0, false, M.Char, M.Vk));
			return;
		}
	}

	FVector2D PageToScreen(const TSharedPtr<SWebBrowserView>& B, FVector2f Local)
	{
		return B->GetCachedGeometry().LocalToAbsolute(FVector2D(Local));
	}

	/** Cross on the page in pointer mode: the element under the pointer is clicked by the page itself, at the pointer's fraction of
	 *  the page (so the display scale never matters), with the pointer and mouse events a real click sends first, then click() (one
	 *  activation: a button submits, a link opens, a box ticks, a field takes the focus and the keyboard opens).
	 *  Slate's routing never got the pad's click to the page (2026-11-18). ProcessMouseButtonDownEvent found no
	 *  window under the point and the test page's Allow button never saw it, the pointer drawn on it; routing along the page
	 *  widget's own path (RoutePointerMoveEvent) asserted inside Slate. The script reads nothing from the page and sends nothing. */
	void ClickPage(const TSharedPtr<SWebBrowserView>& B, FVector2f Local, FVector2f PageSize)
	{
		if (!B.IsValid() || PageSize.X < 1.f || PageSize.Y < 1.f) return;
		const FString Js = FString::Printf(TEXT("(function(fx,fy){var x=fx*innerWidth,y=fy*innerHeight,e=document.elementFromPoint(x,y);if(!e)return;"
			"var o={bubbles:true,cancelable:true,composed:true,view:window,clientX:x,clientY:y,button:0,buttons:1,isPrimary:true,pointerType:'mouse'};"
			"try{e.dispatchEvent(new PointerEvent('pointerdown',o));}catch(_){}e.dispatchEvent(new MouseEvent('mousedown',o));"
			"if(e.focus)e.focus();o.buttons=0;try{e.dispatchEvent(new PointerEvent('pointerup',o));}catch(_){}e.dispatchEvent(new MouseEvent('mouseup',o));"
			"e.click();})(%.5f,%.5f);"), FMath::Clamp(Local.X / PageSize.X, 0.f, 1.f), FMath::Clamp(Local.Y / PageSize.Y, 0.f, 1.f));
		B->ExecuteJavascript(Js);
	}

	void HoverPage(const TSharedPtr<SWebBrowserView>& B, FVector2f Local)
	{
		if (!B.IsValid() || !FSlateApplication::IsInitialized()) return;
		const FVector2D At = PageToScreen(B, Local);
		FSlateApplication::Get().ProcessMouseMoveEvent(FPointerEvent(FSlateApplicationBase::CursorPointerIndex, At, At, TSet<FKey>(), EKeys::Invalid, 0.f, FModifierKeysState()), true);
	}

	void ScrollPage(const TSharedPtr<SWebBrowserView>& B, FVector2f Local, float Notches)
	{
		if (!B.IsValid() || !FSlateApplication::IsInitialized() || FMath::IsNearlyZero(Notches)) return;
		const FVector2D At = PageToScreen(B, Local);
		FSlateApplication::Get().ProcessMouseWheelOrGestureEvent(FPointerEvent(FSlateApplicationBase::CursorPointerIndex, At, At, TSet<FKey>(), EKeys::Invalid, Notches, FModifierKeysState()), nullptr);
	}

	/** The host shown beside the lock, and whether it is one the sign-in may legitimately be on (https, Autodesk or a known IdP). */
	void HostOf(const FString& Url, FString& OutHost, bool& bOutTrusted)
	{
		FString Rest = Url;
		const bool bHttps = Rest.StartsWith(TEXT("https://"), ESearchCase::IgnoreCase);
		int32 I = Rest.Find(TEXT("://"));
		if (I != INDEX_NONE) Rest = Rest.Mid(I + 3);
		int32 End = INDEX_NONE;
		for (const TCHAR Sep : { TEXT('/'), TEXT('?'), TEXT('#') }) { int32 J = INDEX_NONE; if (Rest.FindChar(Sep, J)) End = End == INDEX_NONE ? J : FMath::Min(End, J); }
		OutHost = (End == INDEX_NONE ? Rest : Rest.Left(End)).ToLower();
		static const TCHAR* Trusted[] = { TEXT("autodesk.com"), TEXT("microsoftonline.com"), TEXT("live.com"), TEXT("microsoft.com"), TEXT("okta.com"), TEXT("onelogin.com"), TEXT("pingidentity.com") };
		bOutTrusted = false;
		if (!bHttps || OutHost.Contains(TEXT("@"))) return;
		for (const TCHAR* T : Trusted)
		{
			const FString Suffix = FString(TEXT(".")) + T;
			if (OutHost == T || OutHost.EndsWith(Suffix)) { bOutTrusted = true; return; }
		}
	}
}

bool UCelestialToolsSubsystem::IsSignInTestPage()
{
	return GTestPage;
}

bool UCelestialToolsSubsystem::IsCaptureBlocked()
{
	return GCaptureBlocked && !GTestPage;     // the scripted test page holds no credential and may be recorded; Autodesk's page never
}

FCelestialAutodeskSession& UCelestialToolsSubsystem::AutodeskSession()
{
	TUniquePtr<FCelestialAutodeskSession>& S = SessionPtr();
	const FString ClientId = CVarAutodeskClientId.GetValueOnGameThread().TrimStartAndEnd();
	if (!S.IsValid() || (!S->IsConfigured() && !ClientId.IsEmpty()))
	{
		FCelestialAutodeskSession::FConfig C;
		C.ClientId = ClientId;
		C.LoopbackPort = CVarAutodeskPort.GetValueOnGameThread();
		C.RedirectUri = FString::Printf(TEXT("http://localhost:%d/oauth/callback"), C.LoopbackPort);
		C.bRemember = CVarAutodeskRemember.GetValueOnGameThread() != 0;
		S = MakeUnique<FCelestialAutodeskSession>(C);
		// the encrypted session of this Windows user on this PC, if any. A scripted run (-LECGScript) leaves it alone unless asked
		// (-LECGAutodeskResume): a test never rotates, uses or kills the developer's stored login (single-use refresh tokens)
		FString Script;
		if (!FParse::Value(FCommandLine::Get(), TEXT("LECGScript="), Script) || FParse::Param(FCommandLine::Get(), TEXT("LECGAutodeskResume"))) S->Resume();
	}
	return *S;
}

void UCelestialToolsSubsystem::OpenSignIn(bool bSystemBrowser)
{
	FCelestialAutodeskSession& S = AutodeskSession();
	if (!S.IsConfigured())
	{
		ShowToast(TEXT("Autodesk sign-in is not set up in this build (lecg.Autodesk.ClientId)"));
		PlayUI(TEXT("UI_Negative"));
		return;
	}
	FString ScriptArg;
	if (bSystemBrowser && FParse::Value(FCommandLine::Get(), TEXT("LECGScript="), ScriptArg))
	{
		// a scripted test run never opens the developer's browser (2026-11-12: the first sign-in test did, twice)
		UE_LOG(LogCelestialSignIn, Warning, TEXT("Autodesk sign-in in the system browser refused in a scripted run"));
		return;
	}
	FPanel& P = Panel(this);
	if (View.bSignInOpen) return;
	FString Url = S.BeginSignIn(bSystemBrowser);
	if (Url.IsEmpty()) { ShowToast(S.GetStatus()); PlayUI(TEXT("UI_Negative")); return; }
	if (GTestPage && !bSystemBrowser) Url = GTestUrl;
	P.bSystemBrowser = bSystemBrowser;
	P.OpenedFrame = GFrameCounter;
	View.bSignInOpen = true;
	View.SignInSince = FApp::GetCurrentTime();
	View.SignInField.Reset();
	View.SignInHost.Reset();
	View.bSignInLoading = true;
	View.bSignInPointer = false;
	P.FieldOffAt = 0.0;
	GCaptureBlocked = true;
	PlayUI(TEXT("UI_Open"));
	if (bSystemBrowser) return;      // the PC's browser has the page; the panel only says so

	UWorld* W = GetWorld();
	UGameViewportClient* Viewport = W ? W->GetGameViewport() : nullptr;
	// IWebBrowserModule::Get() loads the module (IsAvailable() only asks whether something loaded it already: test 2026-11-12)
	if (!Viewport || !IWebBrowserModule::Get().IsWebModuleAvailable())
	{
		// never open the PC's browser by itself (it takes the screen from the viewer); B / lecg.SignIn browser does that on request
		S.CancelSignIn();
		View.bSignInOpen = false;
		GCaptureBlocked = false;
		GTestPage = false;
		ShowToast(TEXT("The in-viewer browser is unavailable here. Keyboard: B signs in in your browser"));
		PlayUI(TEXT("UI_Negative"));
		UE_LOG(LogCelestialSignIn, Warning, TEXT("Autodesk sign-in: the in-viewer browser (CEF) is unavailable"));
		return;
	}
	// in-memory browser context - CookieStorageLocation empty and bPersistSessionCookies false, so Autodesk's session
	// cookies live in memory only; they are also deleted the moment the panel closes (CloseSignIn). Measured, not assumed.
	FBrowserContextSettings Ctx(ContextId);
	Ctx.CookieStorageLocation = FString();
	Ctx.bPersistSessionCookies = false;
	Ctx.bIgnoreCertificateErrors = false;
	TWeakObjectPtr<UCelestialToolsSubsystem> Self(this);
	TSharedPtr<SWebBrowserView> Browser;
	SAssignNew(Browser, SWebBrowserView)
		.InitialURL(Url)
		.ShowErrorMessage(true)
		.SupportsTransparency(false)
		.BackgroundColor(FColor(28, 28, 30))
		.BrowserFrameRate(30)
		.ContextSettings(Ctx)
		.ParentWindow(Viewport->GetWindow())
		.OnBeforeNavigation_Lambda([Self](const FString& NavUrl, const FWebNavigationRequest&) -> bool
		{
			// the redirect back to us carries the code: hand it over and never let the page load it
			return Self.IsValid() && Self->AutodeskSession().HandleRedirect(NavUrl);
		})
		.OnBeforePopup_Lambda([Self](FString PopupUrl, FString) -> bool
		{
			// an SSO "new window": open it in the same panel instead of a window the pad cannot reach
			if (!Self.IsValid()) return true;
			FPanel& Pn = Panel(Self.Get());
			if (Self->AutodeskSession().HandleRedirect(PopupUrl)) return true;
			if (Pn.Browser.IsValid()) Pn.Browser->LoadURL(PopupUrl);
			return true;
		})
		.OnUrlChanged_Lambda([Self](const FText& NewUrl)
		{
			if (!Self.IsValid()) return;
			HostOf(NewUrl.ToString(), Self->View.SignInHost, Self->View.bSignInSecureHost);
		})
		.OnTitleChanged_Lambda([Self](const FText& Title) { if (Self.IsValid()) Panel(Self.Get()).PageTitle = Title.ToString().Left(80); })
		.OnLoadStarted_Lambda([Self]()
		{
			if (!Self.IsValid()) return;
			Self->View.bSignInLoading = true;
			// the old page's field goes with it (a navigation fires no focusout); the new page reports its own after loading
			Self->View.SignInField.Reset();
			Panel(Self.Get()).FieldOffAt = FApp::GetCurrentTime();
		})
		.OnLoadCompleted_Lambda([Self]()
		{
			if (!Self.IsValid()) return;
			Self->View.bSignInLoading = false;
			FPanel& Pn = Panel(Self.Get());
			if (Pn.Browser.IsValid()) { Pn.Browser->ExecuteJavascript(FocusScript); FocusPage(Pn.Browser); }
			if (Self->View.SignInField.IsEmpty()) Pn.FieldOffAt = FApp::GetCurrentTime();     // the script's focus report gets its 0.6 s
		})
		.OnLoadError_Lambda([Self]() { if (Self.IsValid()) Self->View.bSignInLoading = false; })
		.OnConsoleMessage_Lambda([Self](const FString& Message, const FString&, int32, EWebBrowserConsoleLogSeverity)
		{
			// only our own focus reports are read; nothing from the page is logged (the test page's verdict is a word, on it only)
			if (GTestPage && Message.StartsWith(TEXT("__lecg:test:"))) { UE_LOG(LogCelestialSignIn, Display, TEXT("Sign-in test page: %s"), *Message.Mid(12)); return; }
			if (!Self.IsValid() || !Message.StartsWith(TEXT("__lecg:kbd:"))) return;
			const FString What = Message.Mid(11);
			UCelestialToolsSubsystem* Tools = Self.Get();
			FPanel& Pn = Panel(Tools);
			if (What == TEXT("off"))
			{
				Tools->View.SignInField.Reset();
				Pn.FieldOffAt = FApp::GetCurrentTime();
				return;
			}
			Pn.FieldOffAt = 0.0;
			Tools->View.SignInField = What == TEXT("password") ? TEXT("password") : TEXT("text");
			if (FApp::GetCurrentTime() - Pn.KeyboardClosedAt < 0.4) return;
			if (!Tools->View.TextEntry.bOpen)
			{
				Tools->OpenSecureTextEntry(What == TEXT("password") ? TEXT("PASSWORD") : TEXT("EMAIL OR TEXT"),
					TEXT("Typing straight into the Autodesk page - the viewer keeps none of it"));
			}
			else if (Tools->View.TextEntry.bSecure)
			{
				Tools->View.TextEntry.Eyebrow = What == TEXT("password") ? TEXT("PASSWORD") : TEXT("EMAIL OR TEXT");
			}
		})
		.OnSuppressContextMenu_Lambda([]() { return true; });
	P.Browser = Browser;
	P.Viewport = Viewport;
	auto Rect = [Self]() -> FVector4f { return Self.IsValid() ? Self->View.SignInRect : FVector4f(0, 0, 0, 0); };
	P.Root = SNew(SOverlay)
		+ SOverlay::Slot()
		.HAlign(HAlign_Left)
		.VAlign(VAlign_Top)
		.Padding(TAttribute<FMargin>::CreateLambda([Rect]() { const FVector4f R = Rect(); return FMargin(R.X, R.Y, 0.f, 0.f); }))
		[
			SNew(SBox)
			.WidthOverride(TAttribute<FOptionalSize>::CreateLambda([Rect]() { return FOptionalSize(FMath::Max(1.f, Rect().Z)); }))
			.HeightOverride(TAttribute<FOptionalSize>::CreateLambda([Rect]() { return FOptionalSize(FMath::Max(1.f, Rect().W)); }))
			[
				Browser.ToSharedRef()
			]
		];
	Viewport->AddViewportWidgetContent(P.Root.ToSharedRef(), 39);     // under the HUD (40): the keyboard and the frame draw over it
	SecureChar = [Self](TCHAR C) { if (Self.IsValid()) SendChar(Panel(Self.Get()).Browser, C); };
	SecureKey = [Self](FName Key, bool bCtrl) { if (Self.IsValid()) SendKey(Panel(Self.Get()).Browser, Key, bCtrl); };
	const FVector4f R = View.SignInRect;
	View.SignInPointer = FVector2f(R.Z * 0.5f, R.W * 0.4f);
	View.SignInPointerAt = 0.0;
	if (APlayerController* PC = PlayerController()) { PC->SetIgnoreMoveInput(true); PC->SetIgnoreLookInput(true); }
	UE_LOG(LogCelestialSignIn, Display, TEXT("Autodesk sign-in opened (in-viewer page, in-memory context)"));
}

void UCelestialToolsSubsystem::CloseSignIn()
{
	FPanel& P = Panel(this);
	if (!View.bSignInOpen && !P.Root.IsValid()) return;
	FCelestialAutodeskSession& S = AutodeskSession();
	if (S.GetState() == FCelestialAutodeskSession::EState::WaitingForUser) S.CancelSignIn();
	if (View.TextEntry.bOpen && View.TextEntry.bSecure) CloseTextEntry(false);
	SecureChar = nullptr;
	SecureKey = nullptr;
	if (P.Browser.IsValid())
	{
		// the Autodesk session cookies go with the panel (the refresh token is the only thing kept, encrypted)
		if (IWebBrowserModule::IsAvailable() && IWebBrowserModule::Get().GetSingleton())
		{
			if (TSharedPtr<IWebBrowserCookieManager> Cookies = IWebBrowserModule::Get().GetSingleton()->GetCookieManager(FString(ContextId))) Cookies->DeleteCookies();
		}
		P.Browser->CloseBrowser();
		P.bUnregisterContext = true;
	}
	if (P.Root.IsValid() && P.Viewport.IsValid()) P.Viewport->RemoveViewportWidgetContent(P.Root.ToSharedRef());
	P.Root.Reset();
	P.Browser.Reset();
	View.bSignInOpen = false;
	View.SignInField.Reset();
	GCaptureBlocked = false;
	GTestPage = false;
	if (FSlateApplication::IsInitialized() && P.Viewport.IsValid() && P.Viewport->GetGameViewportWidget().IsValid())
	{
		FSlateApplication::Get().SetAllUserFocusToGameViewport();
	}
	if (APlayerController* PC = PlayerController())
	{
		// the Issues mode keeps the camera still; outside it the player gets the sticks back
		if (!View.bIssues) { PC->ResetIgnoreMoveInput(); PC->ResetIgnoreLookInput(); }
	}
	PlayUI(TEXT("UI_Close"));
	UE_LOG(LogCelestialSignIn, Display, TEXT("Autodesk sign-in closed (%s)"), *S.GetStatus());
}

FCelestialAccClient* UCelestialToolsSubsystem::AccClient()
{
	return AccClientPtr().Get();
}

namespace
{
	/** The ACC cache lives only as long as a stored session this build remembers: none (never signed in here, Remember 0, or the
	 *  stored login died) = the next person on this Windows account finds nothing of an earlier user's issues on disk. */
	bool KeepAccCache(const FCelestialAutodeskSession* S)
	{
		if (S && !S->Remembers()) return false;
		return IFileManager::Get().FileExists(*(S ? S->GetSessionFile() : CelestialAutodeskAuth::SessionFilePath()));
	}
}

void UCelestialToolsSubsystem::EndAutodeskForExit()
{
	// OnEnginePreExit: the shipped viewer then ends in FastExit, where no static destructor runs (the client's own purge with it)
	AccClientPtr().Reset();
	if (!KeepAccCache(SessionPtr().Get())) IFileManager::Get().DeleteDirectory(*AccCacheRoot(), false, true);
}

void UCelestialToolsSubsystem::TickAccClient()
{
	TUniquePtr<FCelestialAccClient>& C = AccClientPtr();
	const TUniquePtr<FCelestialAutodeskSession>& S = SessionPtr();
	const FCelestialAutodeskSession::EState St = S.IsValid() ? S->GetState() : FCelestialAutodeskSession::EState::SignedOut;
	static bool bOutHandled = false;      // this signed-out stretch already purged what it had to
	if (St != FCelestialAutodeskSession::EState::SignedIn)
	{
		// signed out (or the stored session died, before or after a client existed): the client, what it showed and - unless a
		// remembered login is still stored (a start without network) - its disk cache go
		if (St == FCelestialAutodeskSession::EState::SignedOut || St == FCelestialAutodeskSession::EState::Failed)
		{
			if (C.IsValid()) { C->PurgeCache(); C.Reset(); }
			if (!bOutHandled)
			{
				bOutHandled = true;
				if (!KeepAccCache(S.Get())) IFileManager::Get().DeleteDirectory(*AccCacheRoot(), false, true);
			}
		}
		return;
	}
	bOutHandled = false;
	if (!C.IsValid())
	{
		// the ACC project, model sets and per-file origins this build ships (data, never a secret): <build>/acc or ProjectLibrary.
		// Only a missing or broken file waits 30 s before the next try; a sign-in after a sign-out gets its client at once
		static double NextConfigTry = 0.0;
		const double Now = FPlatformTime::Seconds();
		if (Now < NextConfigTry) return;
		const FString File = FPaths::Combine(CelestialAcc::DataDir(BuildRootDir()), TEXT("acc-issues.json"));
		FString Json, Err;
		CelestialAcc::FConfig Cfg;
		if (!FFileHelper::LoadFileToString(Json, *File) || !Cfg.Parse(Json, Err))
		{
			NextConfigTry = Now + 30.0;
			UE_LOG(LogCelestialSignIn, Warning, TEXT("ACC client: no ACC configuration (%s): %s"), *File, Err.IsEmpty() ? TEXT("missing") : *Err);
			return;
		}
		FCelestialAccClient::FDeps D;
		D.WithToken = [](TFunction<void(const FString&)> Then)
		{
			TUniquePtr<FCelestialAutodeskSession>& Sess = SessionPtr();
			if (Sess.IsValid()) Sess->WithAccessToken(MoveTemp(Then));
			else Then(FString());
		};
		D.TokenRejected = []() { if (SessionPtr().IsValid()) SessionPtr()->InvalidateAccessToken(); };
		D.CacheDir = FPaths::Combine(AccCacheRoot(), Cfg.ProjectId);
		D.bPurgeOnExit = !S->Remembers();     // a session not remembered leaves nothing behind (its own setting, not the cvar now)
		C = MakeUnique<FCelestialAccClient>(Cfg, MoveTemp(D));
		int32 FileCount = 0;
		for (const CelestialAcc::FPlaceModel& M : Cfg.Models) FileCount += M.Files.Num();
		UE_LOG(LogCelestialSignIn, Display, TEXT("ACC client: started for project %s (%d models, %d files)"), *Cfg.ProjectId, Cfg.Models.Num(), FileCount);
	}
	// whose data it is: the user's key (from the profile, a moment after sign-in). A client whose user is gone or changed (a
	// reloaded session from another viewer on this Windows account, a new login) starts over: nothing of one user's issues is
	// shown to, cached for or sent as another
	const FString Key = CelestialAcc::UserKey(S->GetUserId());
	if (C->GetOwnerKey() != Key)
	{
		if (!C->GetOwnerKey().IsEmpty()) { C.Reset(); return; }
		C->SetOwnerKey(Key);
	}
	C->Tick(FPlatformTime::Seconds(), View.bIssues);
}

void UCelestialToolsSubsystem::SignOutAutodesk()
{
	if (View.bSignInOpen) CloseSignIn();
	// the next person on this Windows account sees nothing of this user's ACC: the client, its snapshot and images go
	AccClientPtr().Reset();
	IFileManager::Get().DeleteDirectory(*AccCacheRoot(), false, true);
	AutodeskSession().SignOut();
	View.SignInUser.Reset();
	ShowToast(TEXT("Signed out of Autodesk"));
	PlayUI(TEXT("UI_Close"));
	UE_LOG(LogCelestialSignIn, Display, TEXT("Autodesk signed out (stored session deleted)"));
}

void UCelestialToolsSubsystem::TickSignIn(APlayerController* PC, float DeltaTime)
{
	FPanel& P = Panel(this);
	P.LastDt = DeltaTime;
	if (P.bUnregisterContext && !P.Browser.IsValid())
	{
		if (IWebBrowserModule::IsAvailable() && IWebBrowserModule::Get().GetSingleton()) IWebBrowserModule::Get().GetSingleton()->UnregisterContext(ContextId);
		P.bUnregisterContext = false;
	}
	const bool bConfigured = !CVarAutodeskClientId.GetValueOnGameThread().TrimStartAndEnd().IsEmpty();
	View.bSignInConfigured = bConfigured;
	if (!bConfigured && !SessionPtr().IsValid()) return;
	FCelestialAutodeskSession& S = AutodeskSession();
	S.Tick();
	const FCelestialAutodeskSession::EState St = S.GetState();
	View.SignInState = int32(St);
	View.SignInStatus = S.GetStatus();
	View.SignInUser = St == FCelestialAutodeskSession::EState::SignedIn ? S.GetUserName() : FString();
	TickAccClient();
	if (P.Root.IsValid())
	{
		const FVector2f Size = FVector2f(P.Root->GetCachedGeometry().GetLocalSize());
		if (Size.X > 100.f && Size.Y > 100.f) View.SignInRect = CelestialSignIn::PageRect(Size);
	}
	else if (PC && PC->GetLocalPlayer() && PC->GetLocalPlayer()->ViewportClient)
	{
		FVector2D VS;
		PC->GetLocalPlayer()->ViewportClient->GetViewportSize(VS);
		const float Dpi = FMath::Max(0.25f, PC->GetLocalPlayer()->ViewportClient->GetDPIScale());
		View.SignInRect = CelestialSignIn::PageRect(FVector2f(VS) / Dpi);
	}
	if (!View.bSignInOpen) return;
	GCaptureBlocked = true;
	if (St == FCelestialAutodeskSession::EState::SignedIn)
	{
		CloseSignIn();
		ShowToast(S.GetUserName().IsEmpty() ? FString(TEXT("Signed in to Autodesk")) : FString::Printf(TEXT("Signed in as %s"), *S.GetUserName()));
		PlayUI(TEXT("UI_Confirm"));
		FCelestialDualSense::Get().Pulse(0.45f, 0.06f);
		return;
	}
	if (St == FCelestialAutodeskSession::EState::Failed || (St == FCelestialAutodeskSession::EState::SignedOut && FApp::GetCurrentTime() - View.SignInSince > 1.0))
	{
		const FString Why = S.GetStatus();
		CloseSignIn();
		ShowToast(Why);
		PlayUI(TEXT("UI_Negative"));
		return;
	}
	// a page with no text field any more (Autodesk's Allow page, a "check your email" step): the keyboard goes by itself and the pad
	// points and clicks again. the keyboard stayed up from the email field to the end of the sign-in (log 11-13
	// 15:45:09 -> 15:47:12), so the stick and Cross never reached Allow and the mouse had to
	const double Now = FApp::GetCurrentTime();
	if (View.TextEntry.bOpen && View.TextEntry.bSecure && View.SignInField.IsEmpty() && P.FieldOffAt > 0.0 && !View.bSignInLoading && Now - P.FieldOffAt > 0.6)
	{
		P.FieldOffAt = 0.0;
		CloseTextEntry(false);
		View.bSignInPointer = true;
		View.SignInPointerAt = Now;
		UE_LOG(LogCelestialSignIn, Display, TEXT("Autodesk sign-in: no text field on the page - the keyboard closed, the pad points and clicks"));
	}
	// the page keeps the keyboard focus while it is up (a click on the HUD, or the menu, may have taken it)
	if (P.Browser.IsValid() && !View.bPauseOpen && FSlateApplication::IsInitialized() && !P.Browser->HasAnyUserFocusOrFocusedDescendants()) FocusPage(P.Browser);
}

void UCelestialToolsSubsystem::TickSignInInput(APlayerController* PC)
{
	FPanel& P = Panel(this);
	if (!PC || P.OpenedFrame == GFrameCounter) return;     // the press that opened it does nothing else
	if (View.TextEntry.bOpen && View.TextEntry.bSecure)
	{
		TickTextEntry(PC, P.LastDt);
		if (!View.TextEntry.bOpen) P.KeyboardClosedAt = FApp::GetCurrentTime();
		return;
	}
	auto Pressed = [&](const FKey& K) { return PadPressed.Contains(K.GetFName()); };
	if (Pressed(EKeys::Gamepad_FaceButton_Right) || TakeEsc(PC)) { CloseSignIn(); return; }
	if (Pressed(EKeys::Gamepad_Special_Right)) { SetPauseOpen(true); return; }
	if (P.bSystemBrowser || !P.Browser.IsValid()) return;
	const double Now = FApp::GetCurrentTime();
	const FVector4f R = View.SignInRect;
	// the pointer: left stick, up to 1100 px/s, eased in from the dead zone
	const float* LX = PadAnalog.Find(EKeys::Gamepad_LeftX.GetFName());
	const float* LY = PadAnalog.Find(EKeys::Gamepad_LeftY.GetFName());
	FVector2f Stick(LX ? *LX : 0.f, LY ? -*LY : 0.f);
	const float Mag = Stick.Size();
	if (Mag > 0.18f)
	{
		const float Speed = 1100.f * FMath::Square((Mag - 0.18f) / 0.82f);
		View.SignInPointer += Stick / Mag * Speed * P.LastDt;
		View.SignInPointer.X = FMath::Clamp(View.SignInPointer.X, 2.f, FMath::Max(2.f, R.Z - 2.f));
		View.SignInPointer.Y = FMath::Clamp(View.SignInPointer.Y, 2.f, FMath::Max(2.f, R.W - 2.f));
		View.SignInPointerAt = Now;
		View.bSignInPointer = true;
		HoverPage(P.Browser, View.SignInPointer);
	}
	const float* RY = PadAnalog.Find(EKeys::Gamepad_RightY.GetFName());
	if (RY && FMath::Abs(*RY) > 0.25f) ScrollPage(P.Browser, View.SignInPointer, *RY * 8.f * P.LastDt * 60.f / 10.f);
	if (Pressed(EKeys::Gamepad_DPad_Down)) { SendKey(P.Browser, EKeys::Tab.GetFName(), false); View.bSignInPointer = false; PlayUI(TEXT("UI_Hover")); }
	else if (Pressed(EKeys::Gamepad_DPad_Up)) { SendKey(P.Browser, EKeys::Tab.GetFName(), false, true); View.bSignInPointer = false; PlayUI(TEXT("UI_Hover")); }
	else if (Pressed(EKeys::Gamepad_FaceButton_Bottom))
	{
		// pointer mode (the stick moved it): Cross clicks where it is, however long ago it moved (a 4 s window made a slow Cross on
		// Allow press Enter instead)
		if (View.bSignInPointer) ClickPage(P.Browser, View.SignInPointer, FVector2f(R.Z, R.W));
		else if (!View.SignInField.IsEmpty()) OpenSecureTextEntry(View.SignInField == TEXT("password") ? TEXT("PASSWORD") : TEXT("EMAIL OR TEXT"),
			TEXT("Typing straight into the Autodesk page - the viewer keeps none of it"));
		else SendKey(P.Browser, EKeys::Enter.GetFName(), false);
		PlayUI(TEXT("UI_Confirm"));
		FCelestialDualSense::Get().Pulse(0.2f, 0.03f);
	}
	else if (Pressed(EKeys::Gamepad_RightTrigger)) { SendKey(P.Browser, EKeys::Enter.GetFName(), false); PlayUI(TEXT("UI_Confirm")); }
	else if (Pressed(EKeys::Gamepad_FaceButton_Top))
	{
		P.FieldOffAt = 0.0;      // opened by hand: it stays until Circle, even on a page with no field
		OpenSecureTextEntry(View.SignInField == TEXT("password") ? TEXT("PASSWORD") : TEXT("EMAIL OR TEXT"),
			TEXT("Typing straight into the Autodesk page - the viewer keeps none of it"));
	}
}

void UCelestialToolsSubsystem::SignInCommand(const TArray<FString>& Args)
{
	const FString Verb = Args.Num() ? Args[0].ToLower() : FString(TEXT("status"));
	if (Verb == TEXT("testpage"))
	{
#if !UE_BUILD_SHIPPING
		FString Script;
		if (!FParse::Value(FCommandLine::Get(), TEXT("LECGScript="), Script)) { UE_LOG(LogCelestialSignIn, Warning, TEXT("lecg.SignIn testpage: scripted runs only (-LECGScript)")); return; }
		const FString E = Args.Num() > 1 ? Args[1] : FString(TEXT("qw")), Pw = Args.Num() > 2 ? Args[2] : FString(TEXT("2?"));
		GTestUrl = WriteTestPage(FString::Printf(TEXT("http://localhost:%d/oauth/callback"), CVarAutodeskPort.GetValueOnGameThread()))
			+ TEXT("?e=") + CelestialAutodeskAuth::UrlEncode(E) + TEXT("&p=") + CelestialAutodeskAuth::UrlEncode(Pw);
		GTestPage = true;
		OpenSignIn(false);
#endif
	}
	else if (Verb == TEXT("open")) OpenSignIn(false);
	else if (Verb == TEXT("browser")) OpenSignIn(true);
	else if (Verb == TEXT("close")) CloseSignIn();
	else if (Verb == TEXT("out")) SignOutAutodesk();
	FCelestialAutodeskSession& S = AutodeskSession();
	// a status line only: state, configured, panel - never a token, code or user secret
	UE_LOG(LogCelestialSignIn, Display, TEXT("lecg.SignIn %s: state %d, configured %d, panel %d, keyboard %d, field %s, host %s, title \"%s\", status \"%s\""), *Verb,
		int32(S.GetState()), S.IsConfigured() ? 1 : 0, View.bSignInOpen ? 1 : 0, View.TextEntry.bOpen && View.TextEntry.bSecure ? 1 : 0,
		*View.SignInField, *View.SignInHost, *Panel(this).PageTitle, *S.GetStatus());
}
