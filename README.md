# DRG Community Modkit Project

NOW UPDATED FOR SEASON 7!!! With game shaders, PIE, and blueprint code decompiling all built in!! Have fun!

Demo video:

[![Demo video](https://img.youtube.com/vi/N4ozBJ7QFzk/0.jpg)](https://youtube.com/watch?v=N4ozBJ7QFzk)

## What is this for?

The modkit is almost an exact mirror of DRG's original Unreal project without any of the code implementations. It can be useful for:
- Blueprint modding, when you are making a mod that needs to get references to various game assets or create new ones based off existing assets
- Animation modding, when you want to test out your animations on the skeletons/skeletal meshes already there
- Skin/texture/material/model modding, for testing your assets on existing game assets and meshes in the editor
- Map modding, for example editing the spacerig or making a new map using existing DRG assets

With this modkit, you can make your own content inside of the editor in almost the same way Ghost Ship Games can when developing the game - minus the ability to test blueprint or map mods inside of the editor due to there being no code implementations.

As an example, the [Mission Content Revise](https://mod.io/g/drg/m/massive-content-revise-testing) mod contains thousands of new and edited assets and would not be as good as it is today without the modkit.

## Prerequisites

You need to own DRG and have the game installed.

The disk space that will be used - including custom engine and any intermediate folders created while using the project - is **30GB**. 

If you haven't done so already, [follow these instructions on linking your Epic Games and GitHub accounts](https://www.epicgames.com/help/en-US/c-Category_EpicAccount/c-ConnectedAccounts/how-do-i-link-my-unreal-engine-account-with-my-github-account-a000084938?sessionInvalidated=true). If you don't do this, the below custom engine link will return a 404 not found.

### Windows users

You need to install a [custom build of Unreal Engine 4.27](https://github.com/Buckminsterfullerene02/UnrealEngine/releases/drg-s7) (don't worry, you don't need to build or compile anything!). This build is approximately 15GB smaller than the vanilla build from Epic Games Store.

It is best to install the engine:
- Closer to the root of the drive (if file paths get too long, things break)
- On a file path containing no spaces (some issues occur from not quoting paths correctly)
- Onto an SSD or NVMe
- On the same drive as you intend to put the project

You also need MSVC `v14.24.28315` or later (I think up to `14.29` or `14.3x`), which you can install from the Visual Studio 2022 components installer. 

### Linux users

While I haven't tested it, this project should also work on Linux - you can package mods for Win64 and Linux platforms from here, and the mods will work exactly the same way.

To keep the custom engine build size minimal, it is only built for Win64 platform. Therefore, on Linux, you will need to build the engine from source.

Build the engine version for the latest tag that this project is against - for example, if this project's last tag is `drg-s7`, build on the engine commit on the same tag `drg-s7`. 
https://github.com/Buckminsterfullerene02/UnrealEngine/tags

The instructions for building the engine and project is the same as any other Unreal Engine project on Linux - plenty of tutorials out there.

Note: I haven't tested any of the automation (Suzie, Meatload) on Linux. Results may vary, or require fixups. Please contribute with fixes if required!

## Setting up and opening the project

1. [Clone](https://docs.github.com/en/desktop/contributing-and-collaborating-using-github-desktop/adding-and-cloning-repositories/cloning-and-forking-repositories-from-github-desktop) or fork this repository. You may choose to download as `.zip`, but it will be much harder to get updates to the project if you do not clone it using `git` directly.

2. Open `GameInstallDirectory.txt` and paste in the location of your game install files like the example path. This should be the folder containing the `FSD.exe` file.

> [!Important] 
> Content in the editor is read-only, meaning that even if it allows you to edit the asset, the package cannot be saved and the value will be lost the next time you open the editor. Later on, I will show you how to create uncooked copies of some assets which you can use in your mods.

3. Now right click on `FSD.uproject`, select **Switch Unreal Engine version**, then select to the folder containing the `Engine` folder from the custom engine.

4. Open `FSD.uproject`. It may spend some time compiling some plugins and engine shaders first (2-10 mins depending on your hardware).

## Upgrading from a previous engine and project version

1. Do a `git pull` of the repository so you get all the latest changes

2. Download the new custom engine version (if there is one) and replace the old one with it (by deleting the old one first, then unzipping the new one)

3. Go through step 3 above to switch your `FSD.uproject` file to the new engine install

##  Navigating the project

Once the project is open and you can see all the content, there are some additional tips you need to know to use it properly (aside from common UE editor actions):
- When opening blueprints and widgets, you will just see a properties view. To see more info about the asset:
    - Right click on blueprints and click "Make Uncooked Bluepriny Copy", this then allows you to see the component tree, variables, functions and events
    - Right click on widgets and click "Make Uncooked Widget Copy", this makes a copy of the cooked widget into an uncooked one with the full widget tree and animations
    - Right click on animation blueprints and click "Make Uncooked Animation Blueprint Copy", this does the same as blueprints and widgets
- You can directly ctrl+c ctrl+v cooked data assets (and other simple asset types) into your mods by copying off of game data assets.

## Credits

- 1D-gh - Cooked shader loading code: https://github.com/1D-gh/UnrealEngine/commits/baseshaders/
- Tamashh - Some 4.27 cooked editor work: https://github.com/Tamashh/UnrealEngine-CAS/commits/4.27/
- My own work on DRG/Whiskerwood cooked editor (5.6, 5.7, 5.8): https://github.com/Buckminsterfullerene02/UnrealEngine/tree/sn2-5.7
- trumank - jmap/Suzie

## Legal stuff

GSG have officially approved the creation and distribution of this to the DRG Modding community, as long as you adhere to their [UGC policy](https://drg.mod.io/guides/deep-rock-galactic-ugc-policy) (i.e. don't use the content for anything other than DRG-related production).
