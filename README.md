# DRG Community Modkit Project

NOW UPDATED FOR SEASON 7!!! With game shaders, PIE, and blueprint code decompiling all built in!! Have fun!

## What is this for?

The modkit is almost an exact mirror of DRG's original Unreal project without any of the code implementations. It can be useful for:
- Blueprint modding, when you are making a mod that needs to get references to various game assets or create new ones based off existing assets
- Animation modding, when you want to test out your animations on the skeletons/skeletal meshes already there
- Skin/texture/material/model modding, for testing your assets on existing game assets and meshes in the editor
- Map modding, for example editing the spacerig or making a new map using existing DRG assets

With this modkit, you can make your own content inside of the editor in almost the same way Ghost Ship Games can when developing the game - minus the ability to test blueprint or map mods inside of the editor due to there being no code implementations.

As an example, the [Mission Content Revise](https://mod.io/g/drg/m/massive-content-revise-testing) mod contains thousands of new and edited assets and would not be as good as it is today without the modkit.

If you wish to use this modkit for learning or modding purposes, you __must__ have followed at *least* the [basic modding guide](https://mod.io/g/drg/r/drg-basic-modding-guide) first! If you are using this for blueprint modding, you __must__ have followed the [blueprint modding guide](https://mod.io/g/drg/r/how-to-blueprint-mod) too!

## Download

WIP but engine changes up here (only takes about 30 mins to compile from source, sooo fast on 4.27 wow!): https://github.com/Buckminsterfullerene02/UnrealEngine/tree/drg

I will make a tiny installed engine build release from this (when a few more things are sorted) that will be much smaller than stock 4.27 engine install from Epic Games Store.

But for now you can compile engine yourself and target your FSD.uproject to the engine install.

## Getting game content

Shrimply set your DRG install location in GameInstallDirectory.txt in this repo and open the project!

## Usage

More details here (will populate this with DRG specific stuff later..): https://github.com/Subnautica2Modding/Subnautica2-Project#navigating-the-project

## Credits

Buckminsterfullerene - Modkit creator (we're back for Season 7 baby woooo!!)

1D-gh - Cooked shader loading code: https://github.com/1D-gh/UnrealEngine/commits/baseshaders/
Tamashh - Some 4.27 cooked editor work: https://github.com/Tamashh/UnrealEngine-CAS/commits/4.27/
My own work on Subnautica 2/Whiskerwood cooked editor (5.6, 5.7, 5.8): https://github.com/Buckminsterfullerene02/UnrealEngine/tree/sn2-5.7
trumank - jmap/Suzie

## Legal stuff

GSG have officially approved the creation and distribution of this to the DRG Modding community, as long as you adhere to their [UGC policy](https://drg.mod.io/guides/deep-rock-galactic-ugc-policy) (i.e. don't use the content for anything other than DRG-related production).
