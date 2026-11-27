# SKSE64 2.2.6 against 2.2.8 for the reviewed natives (2026-11-27)

The SKSE natives that count as reads (14 listed ones, and the helper classes `StringUtil` and `Math`)
were read in the sources of tag `v2.2.8` ([skse64-2.2.8.md](skse64-2.2.8.md)). From 0.3.2 the plugin
accepts SKSE 2.2.6 on Skyrim 1.6.1170 as well. This is what that rests on.

## Source compared

- `skse64_2_02_06.7z` from the official GitHub release `v2.2.6` of ianpatt/skse64 (751,136 bytes,
  SHA-256 `d7297f1a1d613e5265e1af4dbbfe8bd37a32719c1ccef363fc6187fa6eba0848`). The archive holds
  `skse64_1_6_1170.dll` (file version 0.2.2.6) and the sources of that build under `src/`; its
  `skse_version.h` says release index 72 and `CURRENT_RELEASE_RUNTIME RUNTIME_VERSION_1_6_1170`.
- Each file below was taken from the archive (`src/skse64/skse64/`) and compared, ignoring line
  endings, with the same file at tag `v2.2.8` fetched through the GitHub contents API.

## Result: 32 files, 27 identical, 5 with changed lines

`-` is 2.2.6, `+` is 2.2.8.

```
PapyrusMath.cpp: identical
PapyrusActor.cpp: 2 changed lines
      -	return (SInt32)HashUtil::CRC32(name, form->formID & 0x00FFFFFF);
      +	return HashItemId(name, form->formID);
PapyrusArmor.cpp: identical
PapyrusForm.cpp: identical
PapyrusGame.cpp: identical
PapyrusMagicEffect.cpp: identical
PapyrusShout.cpp: identical
PapyrusSKSE.cpp: identical
PapyrusSpell.cpp: identical
PapyrusStringUtil.cpp: identical
PapyrusArgs.cpp: identical
PapyrusArgs.h: identical
PapyrusNativeFunctionDef_Base.inl: identical
PapyrusNativeFunctions.h: identical
PapyrusVM.h: identical
PapyrusValue.h: identical
GameData.h: identical
GameData.cpp: 2 changed lines
      -RelocPtr<FacePresetList> g_facePresetList(0x01FEC470);	// aNosetype
      +RelocPtr<FacePresetList> g_facePresetList(0x01FF9470);	// aNosetype
GameExtraData.cpp: 4 changed lines
      -				SInt32 xItemId = (SInt32) HashUtil::CRC32(displayName, type->formID & 0x00FFFFFF);
      +				SInt32 xItemId = HashItemId(displayName, type->formID);
      -		SInt32 baseItemId = (SInt32)HashUtil::CRC32(name, item->formID & 0x00FFFFFF);
      +		SInt32 baseItemId = HashItemId(name, item->formID);
GameExtraData.h: identical
GameBSExtraData.cpp: identical
GameBSExtraData.h: identical
GameTypes.cpp: identical
GameTypes.h: identical
GameForms.h: 3 changed lines
      +
      +typedef TESForm* (*_LookupFormByEditorID)(const char* edid);
      +extern RelocAddr <_LookupFormByEditorID> LookupFormByEditorID;
GameForms.cpp: 1 changed lines
      +RelocAddr <_LookupFormByEditorID> LookupFormByEditorID(0x001E0370);
GameObjects.h: identical
GameReferences.h: identical
GameReferences.cpp: identical
GameRTTI.h: identical
GameAPI.h: identical
GameAPI.cpp: identical
```

None of the changed lines is reached by the reviewed natives:

- `CalcItemId` (PapyrusActor.cpp) and `GetEquipItemData` (GameExtraData.cpp) serve the item-ID
  functions (`GetWornItemId`, `GetEquippedItemId`, `EquipItemById`). `Actor.GetWornForm` and
  `Actor.GetEquippedObject`, the two listed natives of that file, do not call them (bodies read in
  the 2.2.6 archive: `GetEquippedObject` returns `equippedShout` or `thisActor->GetEquippedObject`).
- `g_facePresetList` is used by the character-generation functions only.
- `LookupFormByEditorID` is an addition; nothing in 2.2.6 calls it.

`PapyrusNativeFunctions.h` and `PapyrusNativeFunctionDef_Base.inl`, which define the native function
object the plugin inspects (callback at +0x50), are identical.

## What was not done

- The 2.2.6 DLL was not disassembled function by function. A shape comparison of all functions of
  the two DLLs matched only 1,259 of 2,910: they were built two and a half years apart and the
  compiler output differs throughout, so that comparison decides nothing. The 2.2.8 review was a
  source review as well.
- No game was run with SKSE 2.2.6. If the function object or the callback did not lie where the
  plugin expects them, the native would count as a change, not as a read: the check fails to the
  safe side.
- 2.2.7 (on Nexus for part of one day) was not compared and is not accepted.
