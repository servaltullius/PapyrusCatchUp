Scriptname APBHeavyLoad Hidden
{Heavy script load for the Script Latency Fix NG A/B. Each Worker call is one Papyrus stack that makes rounds x 10
vanilla native reads on the actors of the player's cell, then adds its results under StorageUtil keys that start
with tag. The clock is read once before and once after the loop, so a condition that queues Utility calls pays
at most one frame for each read.}

Function Worker(Int rounds, String tag) Global
	Actor player = Game.GetPlayer()
	Actor[] found = MiscUtil.ScanCellNPCs(player, 0.0, None, True)
	Int n = found.Length
	Keyword npcKeyword = Game.GetFormFromFile(0x00013794, "Skyrim.esm") as Keyword
	Faction playerFaction = Game.GetFormFromFile(0x00000DB1, "Skyrim.esm") as Faction
	Form gold = Game.GetFormFromFile(0x0000000F, "Skyrim.esm")
	Float t0 = Utility.GetCurrentRealTime()
	Int calls = 0
	Int hits = 0
	Float sum = 0.0
	Int i = 0
	While i < rounds
		Actor a = player
		If n > 0
			a = found[i % n]
		EndIf
		If a
			sum += a.GetDistance(player)
			If a.IsInCombat()
				hits += 1
			EndIf
			If a.IsDead()
				hits += 1
			EndIf
			If a.HasKeyword(npcKeyword)
				hits += 1
			EndIf
			sum += a.GetActorValue("Health")
			If a.Is3DLoaded()
				hits += 1
			EndIf
			sum += a.GetPositionX()
			If a.GetRace()
				hits += 1
			EndIf
			If a.GetItemCount(gold) > 0
				hits += 1
			EndIf
			If a.IsInFaction(playerFaction)
				hits += 1
			EndIf
			calls += 10
		EndIf
		i += 1
	EndWhile
	Float t1 = Utility.GetCurrentRealTime()
	StorageUtil.AdjustIntValue(None, tag + ".calls", calls)
	StorageUtil.AdjustIntValue(None, tag + ".hits", hits)
	StorageUtil.FloatListAdd(None, tag + ".t0", t0)
	StorageUtil.FloatListAdd(None, tag + ".t1", t1)
	StorageUtil.IntListAdd(None, tag + ".targets", n)
	StorageUtil.AdjustIntValue(None, tag + ".done", 1)
EndFunction
