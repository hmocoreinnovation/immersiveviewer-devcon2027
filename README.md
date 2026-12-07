<a id="readme-top"></a>
<div align="center">

<a href="https://immersiveviewer-devcon2027.pages.dev"><picture><source media="(prefers-reduced-motion: reduce)" srcset="docs/media/banner.jpg"><img src="docs/media/banner.webp" alt="Create Forma Issues Inside Unreal Engine with the Model Coordination API" width="100%"></picture></a>

**A reviewer can point to a problem in a virtual walkthrough. The hard part comes later, when the coordinator has to find that same element from a screenshot.**

<a href="https://immersiveviewer-devcon2027.pages.dev"><img src="docs/media/readme/btn-site.png" alt="Open the landing page" height="44"></a>&nbsp;&nbsp;<a href="https://immersiveviewer-devcon2027.pages.dev/#film"><picture><source media="(prefers-color-scheme: dark)" srcset="docs/media/readme/btn-film-dark.png"><img src="docs/media/readme/btn-film-light.png" alt="Watch the class film" height="44"></picture></a>

[How it works](#how-it-works) · [Key code](#what-the-class-teaches) · [Design decisions](#design-decisions) · [Repository](#repository) · [References](#references)

</div>

<table align="center"><tr>
<td align="center" width="20%"><h3>3</h3><sub>LEARNING&nbsp;OBJECTIVES</sub></td>
<td align="center" width="20%"><h3>3</h3><sub>PROVEN&nbsp;IN&nbsp;CODE</sub></td>
<td align="center" width="20%"><h3>10</h3><sub>SOURCE&nbsp;FILES</sub></td>
<td align="center" width="20%"><h3>8,035</h3><sub>LINES&nbsp;OF&nbsp;CODE</sub></td>
<td align="center" width="20%"><h3>4</h3><sub>APS&nbsp;SERVICES</sub></td>
</tr></table>

## Overview

At Hermosillo, we used AI-assisted coding to connect our Unreal Engine walkthrough to Autodesk Forma. Reviewers can follow an existing issue into the scene through the Forma Issues API, or pick a Revit element and raise a new issue right where they stand. We’ll show how the Model Coordination API ties that pin to the published model. In our warehouse review, we reopened the issue in Forma and could see both the selected element and the view that prompted the comment.

- **Speaker:** Luis Eduardo Cortés González, Hermosillo
- **Event:** Autodesk DevCon 2027, class proposal
- **Stack:** Unreal Engine plugin in C++, with Unreal automation tests

## Demo

<a href="https://immersiveviewer-devcon2027.pages.dev/#film"><picture><source media="(prefers-reduced-motion: reduce)" srcset="docs/media/poster.jpg"><img src="docs/media/preview.webp" alt="Class film preview" width="100%"></picture></a>

<sub>Class film, 1 min 38 s: open a Forma issue in the walkthrough, raise a new one on the element, then reopen it in Forma. The full film plays on the [landing page](https://immersiveviewer-devcon2027.pages.dev/#film).</sub>

<div align="right"><sub><a href="#readme-top">Back to top</a></sub></div>

## One pin, two worlds

<p align="center"><img src="docs/media/readme/pin-two-worlds.jpg" alt="Issue #26 in the Unreal walk, seen from the air with the X-ray lens open through the roof, above the same issue in Autodesk Forma, pinned on the roof it was raised on. The pin is circled in both." width="100%"></p>

<sub>Issue #26 in the Unreal walk (top) and in Autodesk Forma (bottom), frames from the class recording. The issue panels are cropped out; the map attribution stays.</sub>

## What the class teaches

| # | Learning objective | Evidence |
| :-: | --- | --- |
| 1 | Explain why issue pins only line up when the walkthrough and Forma use the same published Revit model. | <img src="docs/media/readme/pill-code.png" alt="Proven in code" height="20"><br>[`CelestialAccClient.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialAccClient.cpp) · [`CelestialIssueCreate.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialIssueCreate.cpp) |
| 2 | Run coordination meetings in a rendered Unreal Engine walkthrough, opening each Forma issue where it sits in the model. | <img src="docs/media/readme/pill-code.png" alt="Proven in code" height="20"><br>[`CelestialAutodeskAuth.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialAutodeskAuth.cpp) · [`CelestialAccClient.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialAccClient.cpp) · [`CelestialIssues.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialIssues.cpp) |
| 3 | Create a Forma issue from the walkthrough with the Issues and Model Coordination APIs, including its pin and screenshot. | <img src="docs/media/readme/pill-code.png" alt="Proven in code" height="20"><br>[`CelestialIssueCreate.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialIssueCreate.cpp) · [`CelestialAccClient.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialAccClient.cpp) |

Key code, from the files above:

<details>
<summary><b>A pin is placed only when its model matches a published file the walkthrough was built from.</b> <code>CelestialAccClient.cpp</code>, lines 901-915</summary>

```cpp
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
```

[View lines 901-915 on GitHub](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialAccClient.cpp#L901-L915)

</details>

<details>
<summary><b>Builds the Forma Issues API request for the project’s issues.</b> <code>CelestialAccClient.cpp</code>, lines 404-412</summary>

```cpp
FString BuildIssueListUrl(const FString& ProjectId, int32 Limit, int32 Offset, bool bDeleted, const FString& UpdatedSince,
    const FString& LinkedDocumentUrn, const FString& SortBy)
{
    FString Q = FString::Printf(TEXT("limit=%d&offset=%d&filter%%5Bdeleted%%5D=%s"), Limit, Offset, bDeleted ? TEXT("true") : TEXT("false"));
    if (!UpdatedSince.IsEmpty()) Q += TEXT("&filter%5BupdatedAt%5D=") + Enc(UpdatedSince + TEXT(".."));
    if (!LinkedDocumentUrn.IsEmpty()) Q += TEXT("&filter%5BlinkedDocumentUrn%5D=") + Enc(LinkedDocumentUrn);
    if (!SortBy.IsEmpty()) Q += TEXT("&sortBy=") + Enc(SortBy);
    return FString(ApiBase) + TEXT("/construction/issues/v1/projects/") + Enc(ProjectId) + TEXT("/issues?") + Q;
}
```

[View lines 404-412 on GitHub](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialAccClient.cpp#L404-L412)

</details>

<details>
<summary><b>The new issue’s view and its 3D pushpin on the Revit element.</b> <code>CelestialAccClient.cpp</code>, lines 671-687</summary>

```cpp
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
```

[View lines 671-687 on GitHub](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialAccClient.cpp#L671-L687)

</details>

<div align="right"><sub><a href="#readme-top">Back to top</a></sub></div>

## How it works

<picture><source media="(prefers-color-scheme: dark)" srcset="docs/media/diagram-dark.png"><img src="docs/media/diagram-light.png" alt="How it works: Unreal Engine (The walkthrough, with this C++ plugin), then APS Authentication (OAuth 2.0 with PKCE, desktop app), then Forma Issues API (Read issues; attach the reviewer's view), then Model Coordination API (Pin the issue to the Revit element), then Autodesk Forma (The project's issues, pinned)." width="100%"></picture>

| APS API | Used for |
| --- | --- |
| Authentication API (v2) | The reviewer signs in with their own Autodesk account: authorization code with PKCE, as a desktop app |
| Forma Issues API | Lists the project’s issues, their types, comments and attachments; attaches the reviewer’s view to a new issue |
| Model Coordination API | Creates the issue with a 3D pushpin on the Revit element under review |
| Data Management API and OSS | Stores the screenshot through a signed upload before it is attached |

<div align="right"><sub><a href="#readme-top">Back to top</a></sub></div>

## Design decisions

- **Sign-in on Autodesk’s own page.** Authorization code with PKCE (S256) as a desktop app; the session is sealed with Windows DPAPI, bound to this app and the Windows user. [`CelestialAutodeskAuth.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialAutodeskAuth.cpp)
- **Polite to the APIs.** One request at a time, a 30-per-minute budget for Forma Issues, a pause on 429 that honours Retry-After, backoff on 5xx and a single token refresh on 401. [`CelestialAccClient.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialAccClient.cpp)
- **Pins land on the element.** Each pushpin position plus the viewable’s global offset is converted from model feet to Unreal units against that model’s origin, and Revit UniqueIds are matched to IfcGUIDs to find the actor. [`CelestialAccClient.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialAccClient.cpp)
- **Tokens go to Autodesk only.** The screenshot’s signed upload URL receives no token; the APS token is sent to developer.api.autodesk.com and nowhere else. [`CelestialIssueCreate.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialIssueCreate.cpp)

<div align="right"><sub><a href="#readme-top">Back to top</a></sub></div>

## Repository

<details>
<summary>Folder tree</summary>

```text
Plugins/
└── CelestialDateBridge/
    ├── Source/
    │   └── CelestialDateBridge/
    │       ├── Private/
    │       │   ├── Tests/
    │       │   │   └── CelestialAutodeskAuthTests.cpp
    │       │   ├── CelestialAccClient.cpp
    │       │   ├── CelestialAccClient.h
    │       │   ├── CelestialAutodeskAuth.cpp
    │       │   ├── CelestialAutodeskAuth.h
    │       │   ├── CelestialIssueCreate.cpp
    │       │   ├── CelestialIssues.cpp
    │       │   └── CelestialSignIn.cpp
    │       └── CelestialDateBridge.Build.cs
    └── CelestialDateBridge.uplugin
```

</details>

| File | Language | Lines | Role |
| --- | --- | --: | --- |
| [`CelestialAccClient.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialAccClient.cpp) | C++ | 1,847 | Reads the project's issues, types, comments and attachments through the Forma Issues API, and places each pin in Unreal coordinates. |
| [`CelestialIssueCreate.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialIssueCreate.cpp) | C++ | 1,533 | The new-issue flow: finds the element's model set (Model Coordination API), uploads the reviewer's view (Data Management + OSS signed upload) and attaches it to the issue. |
| [`CelestialAutodeskAuth.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialAutodeskAuth.cpp) | C++ | 759 | Signs the reviewer in with APS Authentication v2: authorization code with PKCE, as a desktop app with no secret. |
| [`CelestialIssues.cpp`](Plugins/CelestialDateBridge/Source/CelestialDateBridge/Private/CelestialIssues.cpp) | C++ | 2,453 | The in-walkthrough issue view: flies to the pin and opens the X-ray lens through roofs and slabs around it. |

<div align="right"><sub><a href="#readme-top">Back to top</a></sub></div>

## Screenshots

<table>
<tr>
<td width="50%" valign="top"><img src="docs/media/readme/fig-1.jpg" alt="A warehouse interior in Unreal Engine with yellow electrical conduits and panels, and Forma issue pins #5, #11 and #24 floating over the elements they belong to." width="100%"><br><sub><b>Fig. 1</b> Forma issues, pinned to the elements they were raised on.</sub></td>
<td width="50%" valign="top"><img src="docs/media/readme/fig-2.jpg" alt="Diagram from the class film: Unreal Engine creates issues through the Model Coordination API and the Issues API with OSS, and reads them back through the Issues API and Model Derivative, from Autodesk Forma." width="100%"><br><sub><b>Fig. 2</b> The APS calls, both ways: create from the walkthrough, read back from Forma.</sub></td>
</tr>
</table>

<div align="right"><sub><a href="#readme-top">Back to top</a></sub></div>

## References

1. [Get a 3-legged token with Authorization Code grant (PKCE)](https://aps.autodesk.com/en/docs/oauth/v2/tutorials/get-3-legged-token-pkce/), Autodesk Platform Services
2. [RFC 7636: Proof Key for Code Exchange (PKCE)](https://www.rfc-editor.org/rfc/rfc7636), IETF
3. [ACC Issues API field guide](https://aps.autodesk.com/en/docs/acc/v1/overview/field-guide/issues/), Autodesk Platform Services
4. [ACC Issues API: GET issues](https://aps.autodesk.com/en/docs/acc/v1/reference/http/issues-issues-GET/), Autodesk Platform Services
5. [ACC Issues API: POST attachments](https://aps.autodesk.com/en/docs/acc/v1/reference/http/issues-attachments-POST/), Autodesk Platform Services
6. [Model Coordination API field guide](https://aps.autodesk.com/en/docs/bim360/v1/overview/field-guide/model-coordination/), Autodesk Platform Services
7. [Data Management API: upload a file (signed S3 upload)](https://aps.autodesk.com/en/docs/data/v2/tutorials/upload-file/), Autodesk Platform Services
8. [HTTP requests in Unreal Engine](https://dev.epicgames.com/documentation/en-us/unreal-engine/http-requests-in-unreal-engine), Epic Games

## Related classes

<table><tr>
<td width="50%" valign="top"><a href="https://formasequence-devcon2027.pages.dev"><img src="docs/media/readme/related-formasequence.jpg" alt="Forma Sequence: Build Your Construction Sequence in Revit. Play It Back with APS." width="100%"></a><br><b><a href="https://formasequence-devcon2027.pages.dev">Forma Sequence: Build Your Construction Sequence in Revit. Play It Back with APS.</a></b><br><sub><a href="https://github.com/hmocoreinnovation/formasequence-devcon2027">Code on GitHub</a></sub></td>
<td width="50%" valign="top"><a href="https://formaspatialgraph-devcon2027.pages.dev"><img src="docs/media/readme/related-formasptialgraph.jpg" alt="Forma Spatial Graph: Spot Red Flags in Autodesk Forma with 2D and 3D Activity Embeddings" width="100%"></a><br><b><a href="https://formaspatialgraph-devcon2027.pages.dev">Forma Spatial Graph: Spot Red Flags in Autodesk Forma with 2D and 3D Activity Embeddings</a></b><br><sub><a href="https://github.com/hmocoreinnovation/formasptialgraph-devcon2027">Code on GitHub</a></sub></td>
</tr></table>

## Notice

This repository supports a class proposal for Autodesk DevCon 2027. It holds a curated selection of the source files behind the class, as built at Hermosillo, and does not build or run on its own. Account, project, model and file identifiers are read from environment variables or replaced with placeholders; credentials are never stored in code.

© 2026 Hermosillo. All rights reserved.
