include(Ffmpeg)
include(FetchContent)
openyamm_configure_ffmpeg()

FetchContent_GetProperties(imgui SOURCE_DIR OPENYAMM_IMGUI_SOURCE_DIR)
FetchContent_GetProperties(bgfx SOURCE_DIR OPENYAMM_BGFX_FETCH_SOURCE_DIR)

add_library(openyamm_game STATIC
    render/RuntimeShader.cpp
    render/CinematicGrading.cpp
    render/WaterRenderer.cpp
    render/ShieldDomeRenderer.cpp
    render/SpellAreaMarkerRenderer.cpp
    render/SurfaceReflectionBinding.cpp
    render/WeatherRenderer.cpp
    render/WeatherRoofMap.cpp
    render/SkyPresets.cpp
    render/SkyRenderer.cpp
    app/ScreenManager.cpp
    app/GameInputSystem.cpp
    app/GamepadBindings.cpp
    app/GamepadDevices.cpp
    app/GamepadMapper.cpp
    app/GamepadNavigation.cpp
    app/ProfilingControl.cpp
    arcomage/ArcomageAi.cpp
    arcomage/ArcomageLoader.cpp
    arcomage/ArcomageRules.cpp
    data/ActorNameResolver.cpp
    debug/DebugConsole.cpp
    debug/GameplayDebugTrace.cpp
    debug/MawTestParties.cpp
    debug/GameImGuiBgfxRenderer.cpp
    debug/ScreenshotCaptureService.cpp
    debug/VideoCapture.cpp
    debug/ScreenshotTour.cpp
    debug/PinInbox.cpp
    debug/ExitPose.cpp
    debug/AiArena.cpp
    debug/AiArenaOverlay.cpp
    debug/MenuInputTour.cpp
    data/GameDataRepository.cpp
    app/GameSession.cpp
    coop/CharacterFile.cpp
    coop/CoopBodies.cpp
    coop/CoopCharacter.cpp
    coop/CoopInvitation.cpp
    coop/CoopLobbyBrowser.cpp
    coop/CoopCodec.cpp
    coop/CoopSession.cpp
    coop/ReplicaWorldCalls.cpp
    audio/GameAudioSystem.cpp
    audio/WorldAmbientSounds.cpp
    audio/MusicStream.cpp
    tables/ChestTable.cpp
    tables/AwardTable.cpp
    tables/JournalAutonoteTable.cpp
    tables/JournalHistoryTable.cpp
    tables/JournalQuestTable.cpp
    tables/CharacterInspectTable.cpp
    tables/CharacterDollTable.cpp
    tables/ClassMultiplierTable.cpp
    tables/ClassSkillTable.cpp
    events/EventDialogContent.cpp
    events/EventRuntime.cpp
    events/MechanismAudio.cpp
    events/ScriptedEventTimer.cpp
    tables/FaceAnimationTable.cpp
    fx/ParticleRecipes.cpp
    fx/TimeStopScreenEffect.cpp
    fx/ProjectileEffectBindings.cpp
    fx/ProjectileModelBindings.cpp
    tables/ItemModelBindings.cpp
    fx/SpellAuraEffectBindings.cpp
    fx/EffectSystem.cpp
    fx/EffectRenderer.cpp
    fx/import/EffectDefinitionLoader.cpp
    fx/import/EffectResourceLibrary.cpp
    fx/ParticleRenderer.cpp
    fx/ParticleSystem.cpp
    fx/MistWisps.cpp
    fx/WorldFxRenderer.cpp
    fx/WorldFxRenderResources.cpp
    fx/TalkPortraitFrame.cpp
    fx/ActorClipSounds.cpp
    fx/ActorClipEffects.cpp
    fx/WorldFxSystem.cpp
    gameplay/GameMechanics.cpp
    gameplay/GameplayActionController.cpp
    gameplay/GameplayWorldItemPolicy.cpp
    gameplay/SearchableLootPropRuntime.cpp
    gameplay/LootContainerRuntime.cpp
    gameplay/CombatLog.cpp
    gameplay/GameplayCombatController.cpp
    gameplay/GameplayController.cpp
    gameplay/CorpseLootRuntime.cpp
    gameplay/GameplayLootFilter.cpp
    gameplay/WorldItemSpotter.cpp
    gameplay/ArcaneWorldEffects.cpp
    gameplay/MonsterDeathExplosion.cpp
    gameplay/ChestRuntime.cpp
    gameplay/BountyHuntRuntime.cpp
    gameplay/ActorNameText.cpp
    gameplay/ArenaRuntime.cpp
    gameplay/ArmageddonSpell.cpp
    gameplay/AwardRuntime.cpp
    gameplay/GameplayBolsterRuntime.cpp
    gameplay/ActorBehaviorCatalog.cpp
    gameplay/ActorBehaviorRuntime.cpp
    gameplay/ActorAiTrace.cpp
    gameplay/GameplayActorAiSystem.cpp
    gameplay/ScriptedActorMoves.cpp
    gameplay/Mm9ActorRules.cpp
    gameplay/Mm9DialogueSpeaker.cpp
    gameplay/GameplayActorHitFeedback.cpp
    gameplay/GameplayActorShields.cpp
    gameplay/GameplayActorModifiers.cpp
    gameplay/CinematicRuntime.cpp
    gameplay/GameplayMonsterSpawn.cpp
    gameplay/MeleeContactEffects.cpp
    gameplay/GameplayActorService.cpp
    gameplay/GameplayDialogController.cpp
    gameplay/GameplayDialogUiFlow.cpp
    gameplay/GameplayFxService.cpp
    gameplay/GameplayHeldItemController.cpp
    gameplay/GameplayHudInputController.cpp
    gameplay/GameplayInputController.cpp
    gameplay/GameplayInteractionController.cpp
    gameplay/GameplayItemService.cpp
    gameplay/PlayerCommands.cpp
    gameplay/GameplayWorldItemInteraction.cpp
    gameplay/InteractiveDecorationRules.cpp
    gameplay/MonsterSpellSupport.cpp
    gameplay/MercenaryRecruitmentRuntime.cpp
    gameplay/GameplayOverlayInputController.cpp
    gameplay/GameplayAlchemyBenchInputController.cpp
    gameplay/GameplayCraftingBenchInputController.cpp
    gameplay/GameplayPartyOverlayInputController.cpp
    gameplay/GameplayProjectileService.cpp
    gameplay/GameplayScreenController.cpp
    gameplay/GameplayScreenState.cpp
    gameplay/GameplaySaveLoadUiSupport.cpp
    gameplay/GameplaySpellActionController.cpp
    gameplay/GameplaySpellService.cpp
    gameplay/GenericActorDialog.cpp
    gameplay/HouseInteraction.cpp
    gameplay/HouseServiceRuntime.cpp
    gameplay/JournalArcomageRuntime.cpp
    gameplay/JournalQuestRuntime.cpp
    gameplay/NpcFollowerRuntime.cpp
    gameplay/ReputationRuntime.cpp
    gameplay/StealingRuntime.cpp
    gameplay/SavePreviewImage.cpp
    gameplay/StoryTextFormatter.cpp
    gameplay/TreasureRuntime.cpp
    gameplay/TurnBasedCombatRuntime.cpp
    gameplay/TravelRuntime.cpp
    pathfinding/ActorPathRuntime.cpp
    audio/HouseVideoPlayer.cpp
    content/CompletionCertificates.cpp
    content/ContentManifest.cpp
    content/ContentTableComposer.cpp
    content/NamedMods.cpp
    content/WorldDecorations.cpp
    content/RulesetDefinition.cpp
    content/RulesetOptions.cpp
    items/InventoryItemUseRuntime.cpp
    items/AlchemyBenchRuntime.cpp
    items/PotionUpkeep.cpp
    items/CraftingRuntime.cpp
    items/InventoryBags.cpp
    items/ItemSearch.cpp
    items/QuickItemSlots.cpp
    items/InventoryItemMixingRuntime.cpp
    maps/MapPresentation.cpp
    mm9/Mm9MapTransition.cpp
    mm9/Mm9BarrelRuntime.cpp
    mm9/Mm9PrimaryStats.cpp
    mm9/Mm9TeacherSchedule.cpp
    mm9/Mm9TransportRoute.cpp
    mm9/Mm9PositionedTransitionRuntime.cpp
    mm9/Mm9RudeDialogue.cpp
    mm9/Mm9HirelingTable.cpp
    mm9/Mm9HirelingCombat.cpp
    mm9/Mm9HirelingServices.cpp
    mm9/Mm9HirelingHud.cpp
    mm9/Mm9Formation.cpp
    mm9/Mm9SkillTrainer.cpp
    mm9/Mm9QuestMarkers.cpp
    data/GameDataLoader.cpp
    outdoor/HeadlessOutdoorDiagnostics.cpp
    tables/HouseTable.cpp
    tables/IconFrameTable.cpp
    items/ItemEnchantTables.cpp
    items/ItemEnchantRuntime.cpp
    items/ItemGenerator.cpp
    items/ItemRuntime.cpp
    items/WorldItemShape.cpp
    tables/ItemTable.cpp
    indoor/IndoorRenderer.cpp
    indoor/IndoorGameView.cpp
    indoor/IndoorTerrainSurface.cpp
    indoor/IndoorOpenSkyWeather.cpp
    indoor/IndoorFaceDrawGroups.cpp
    indoor/IndoorLightingRuntime.cpp
    indoor/IndoorPartyRuntime.cpp
    indoor/IndoorLightReach.cpp
    indoor/IndoorPortalVisibility.cpp
    indoor/IndoorPortalDebugView.cpp
    indoor/IndoorRendererPortalDebug.cpp
    indoor/IndoorWorldRuntime.cpp
    maps/MapAssetLoader.cpp
    maps/DecorationModelPlacement.cpp
    maps/ActorModelManifest.cpp
    maps/DecorationModelManifest.cpp
    maps/DecorationModelSet.cpp
    maps/MapDecorationTextures.cpp
    maps/MapLayoutIdentity.cpp
    maps/MapStateCarryOver.cpp
    tables/MapStats.cpp
    gameplay/MasteryTeacherDialog.cpp
    gameplay/TrainerDirectory.cpp
    gameplay/HouseDoors.cpp
    gameplay/QuestHandInMarkers.cpp
    tables/MonsterProjectileTable.cpp
    tables/MonsterTable.cpp
    tables/MonsterShields.cpp
    tables/MonsterModifiers.cpp
    tables/MonsterRelationAddOns.cpp
    tables/MergedBaseTables.cpp
    tables/WebOfWorldsTable.cpp
    tables/MapEntranceTable.cpp
    tables/PotionEffectTable.cpp
    rules/CombatRules.cpp
    rules/ArcaneSpellRules.cpp
    rules/CrowdControlDiminishing.cpp
    rules/ExperienceRules.cpp
    rules/GameRules.cpp
    rules/ItemRules.cpp
    rules/LootFilter.cpp
    rules/MonsterRules.cpp
    rules/maw/MawAuraReport.cpp
    rules/maw/MawAuras.cpp
    rules/maw/MawBalanceModel.cpp
    rules/maw/MawCharacterSheet.cpp
    rules/maw/MawCombatFormulas.cpp
    rules/maw/MawCombatRules.cpp
    rules/maw/MawExperienceCurve.cpp
    rules/maw/MawExperienceRules.cpp
    rules/maw/MawGameState.cpp
    rules/maw/MawItemData.cpp
    rules/maw/MawItemFormulas.cpp
    rules/maw/MawItemRules.cpp
    rules/maw/MawMadnessLedger.cpp
    rules/maw/MawMonsterLevels.cpp
    rules/maw/MawMonsterInspect.cpp
    rules/maw/MawMonsterRules.cpp
    rules/maw/MawProgress.cpp
    rules/maw/MawNpcPresence.cpp
    rules/maw/MawRules.cpp
    rules/maw/MawRulesFactory.cpp
    rules/maw/MawSkillFormulas.cpp
    rules/maw/MawClassRules.cpp
    rules/maw/MawClassSpells.cpp
    rules/maw/MawCraftingData.cpp
    rules/maw/MawDimensionMaps.cpp
    rules/maw/MawCraftingRules.cpp
    rules/maw/MawPotionRules.cpp
    rules/maw/MawPromotions.cpp
    rules/maw/MawSkillRules.cpp
    rules/maw/MawSpellFormulas.cpp
    rules/maw/MawSoloTalents.cpp
    rules/maw/MawSpellRules.cpp
    rules/maw/MawTexts.cpp
    rules/maw/MawTrainerHints.cpp
    rules/RandomStreams.cpp
    rules/ClassRules.cpp
    rules/CraftingRules.cpp
    rules/PotionRules.cpp
    rules/SkillRules.cpp
    rules/SoloTalents.cpp
    rules/SpellRules.cpp
    tables/NpcDialogTable.cpp
    tables/ObjectTable.cpp
    render/SpriteAtlasCook.cpp
    render/SpriteAtlasCache.cpp
    render/ActorModelPreview.cpp
    render/FirstPersonViewModel.cpp
    render/FirstPersonViewModelFx.cpp
    render/FirstPersonViewModelKit.cpp
    render/HeldWeapons.cpp
    render/NativeSpriteTextureCache.cpp
    render/SpriteAtlasMipmaps.cpp
    outdoor/OutdoorBillboardRenderer.cpp
    outdoor/OutdoorSpatialFxRuntime.cpp
    outdoor/OutdoorGameplayInputController.cpp
    outdoor/OutdoorInteractionController.cpp
    outdoor/OutdoorLightingRuntime.cpp
    outdoor/OutdoorLightingData.cpp
    render/lighting/BakedLightingFormat.cpp
    indoor/IndoorBakedLighting.cpp
    indoor/IndoorBakeSceneExport.cpp
    render/IndoorStaticLighting.cpp
    outdoor/OutdoorNavigationData.cpp
    outdoor/OutdoorRenderData.cpp
    outdoor/OutdoorMechanismRuntime.cpp
    outdoor/OutdoorPresentationController.cpp
    outdoor/TerrainBushSet.cpp
    outdoor/TerrainDecorationData.cpp
    outdoor/TerrainDecorationRenderer.cpp
    outdoor/OutdoorTerrainMaterials.cpp
    outdoor/OutdoorRenderer.cpp
    outdoor/OutdoorMeadow.cpp
    outdoor/OutdoorMovementDriver.cpp
    outdoor/OutdoorPartyRuntime.cpp
    outdoor/OutdoorWorldRuntime.cpp
    outdoor/WeatherAudio.cpp
    outdoor/WeatherModel.cpp
    outdoor/WeatherPresentation.cpp
    party/Party.cpp
    party/SpellCooldowns.cpp
    party/CampaignState.cpp
    party/BattleOrders.cpp
    party/EventSpellBuffs.cpp
    party/LloydsBeaconRuntime.cpp
    party/PlaythroughNames.cpp
    party/PlaythroughStatistics.cpp
    party/PlaythroughSeal.cpp
    party/PartySpellSystem.cpp
    party/WorldSpells.cpp
    items/PriceCalculator.cpp
    tables/ReadableScrollTable.cpp
    render/TextureFiltering.cpp
    render/TerrainMaterialConfig.cpp
    render/TerrainMaterialSet.cpp
    tables/PortraitFxEventTable.cpp
    tables/PotionMixingTable.cpp
    tables/PotionNoteTable.cpp
    tables/PortraitEnums.cpp
    tables/PortraitFrameTable.cpp
    tables/RaceStartingStatsTable.cpp
    tables/RosterTable.cpp
    maps/SaveGame.cpp
    scenario/ScenarioHeadlessCommand.cpp
    scenario/ScenarioRuntimeDriver.cpp
    scenario/ScenarioRunner.cpp
    scenario/ScenarioYamlLoader.cpp
    audio/SoundCatalog.cpp
    SpawnPreview.cpp
    party/SkillData.cpp
    tables/SpeechReactionTable.cpp
    ui/SpellbookUiLayout.cpp
    party/SpellSchool.cpp
    tables/SpellTable.cpp
    tables/SpellFxTable.cpp
    tables/TransitionTable.cpp
    tables/LiquidTable.cpp
    tables/TextureFrameTable.cpp
    outdoor/OutdoorGameView.cpp
    outdoor/OutdoorDistantSea.cpp
    ui/GameplayDialogueRenderer.cpp
    ui/HouseShopLayout.cpp
    ui/HouseShopLedger.cpp
    ui/GameplayHouseShopLedgerRenderer.cpp
    ui/SpellbookKnowledgeMarkers.cpp
    ui/CombatFloatingText.cpp
    ui/EnemyHealthBarRenderer.cpp
    ui/GameplayHudRenderer.cpp
    ui/GameplayUiSkin.cpp
    ui/HudDrawList.cpp
    ui/GameplayPortraitGems.cpp
    ui/GameplayBuffHud.cpp
    ui/GameplaySoloHud.cpp
    ui/GameplaySoloTalentsPage.cpp
    ui/GameplayMenuRing.cpp
    ui/GameplaySoloBarSelector.cpp
    ui/GameplayCombatLogPanel.cpp
    ui/CalendarText.cpp
    ui/GameplayHudCommon.cpp
    ui/GameplayHudOverlaySupport.cpp
    ui/GameplayHudOverlayRenderer.cpp
    ui/GameplayDebugOverlayRenderer.cpp
    ui/GameplaySpellTargetingOverlayRenderer.cpp
    ui/GameplayUiRenderer.cpp
    gameplay/GameplaySpeechRules.cpp
    gameplay/PartyHostileAlert.cpp
    gameplay/GameplayScreenRuntime.cpp
    gameplay/VoiceLineQueue.cpp
    ui/GameplayAlchemyBenchRenderer.cpp
    ui/GameplayAlchemyBenchView.cpp
    ui/GameplayLootSummaryRenderer.cpp
    ui/GameplayModalOverlays.cpp
    ui/GameplayFormationBuilder.cpp
    ui/GameplayWebOfWorlds.cpp
    ui/GameplayBattleOrders.cpp
    ui/GameplayCraftingBenchRenderer.cpp
    ui/GameplayCraftingBenchView.cpp
    ui/GameplayJournalAuras.cpp
    ui/GameplayJournalProgress.cpp
    ui/GameplayJournalTrainers.cpp
    ui/GameplayMapEntrances.cpp
    ui/GameplayMapProgressBar.cpp
    ui/GameplayMapProgressText.cpp
    ui/GameplayQuickItems.cpp
    ui/GameplayTransportSchedule.cpp
    ui/GameplayMm9TalkBar.cpp
    ui/GameplayMm9TalkBarScroll.cpp
    ui/GameplayPartyOverlayRenderer.cpp
    ui/GameplayStatisticsScreen.cpp
    ui/GameplayUiOverlayOrchestrator.cpp
    ui/GameplayUiRuntime.cpp
    ui/KeyboardScreenLayout.cpp
    ui/MenuScreenBase.cpp
    ui/GameplayUiController.cpp
    ui/UiLayoutManager.cpp
    ui/MenuSettingsModel.cpp
    ui/MenuDesignScreen.cpp
    ui/screens/MainMenuLootFilter.cpp
    ui/screens/MainMenuScreen.cpp
    ui/screens/ArcomageScreen.cpp
    ui/screens/CutsceneVideoScreen.cpp
    ui/screens/CoopMenuScreen.cpp
    ui/screens/LoadGameScreen.cpp
    ui/screens/LoadingOverlayScreen.cpp
    ui/screens/NewGameScreen.cpp
    ui/screens/NewGameScreenPartySheet.cpp
    ui/screens/PartyCreationSheet.cpp
    ui/screens/WinGameScreen.cpp
    scene/IndoorSceneRuntime.cpp
    scene/OutdoorSceneRuntime.cpp
    app/main.cpp
    app/GameApplication.cpp
    app/KeyboardBindings.cpp
    app/GameSettings.cpp
    app/ContentSetup.cpp
    app/GameUpdater.cpp
    ${OPENYAMM_IMGUI_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
)

if (APPLE)
    target_sources(openyamm_game PRIVATE app/AppleBundlePaths.cpp)
    # Package builds pass OPENYAMM_RELEASE_VERSION with -D; the top CMakeLists.txt declares it after this file.
    if (NOT IOS AND DEFINED OPENYAMM_RELEASE_VERSION AND NOT OPENYAMM_RELEASE_VERSION MATCHES "^(dev)?$")
        # The release the downloaded OpenYAMM.app installs (packaging/UPDATER_PLAN.md 9.4); development bundles install
        # nothing.
        set_property(SOURCE app/AppleBundlePaths.cpp APPEND PROPERTY COMPILE_DEFINITIONS
            "OPENYAMM_APPLE_PACKAGE_VERSION=\"${OPENYAMM_RELEASE_VERSION}\"")
    endif()
endif()

target_include_directories(openyamm_game
    PRIVATE
        ${CMAKE_SOURCE_DIR}
        ${OPENYAMM_IMGUI_SOURCE_DIR}
        ${OPENYAMM_BGFX_FETCH_SOURCE_DIR}/3rdparty
)

set_property(
    SOURCE debug/GameImGuiBgfxRenderer.cpp
    APPEND
    PROPERTY INCLUDE_DIRECTORIES
        ${OPENYAMM_IMGUI_SOURCE_DIR}
        ${OPENYAMM_BGFX_FETCH_SOURCE_DIR}/examples/common/imgui
        ${OPENYAMM_BGFX_FETCH_SOURCE_DIR}/3rdparty
)

if (NOT OPENYAMM_RUNTIME_SHADER_PATH STREQUAL "")
    set(openyammBgfxShaderDir "${OPENYAMM_RUNTIME_SHADER_PATH}")
elseif (ANDROID OR WIN32 OR APPLE OR OPENYAMM_SWITCH)
    set(openyammBgfxShaderDir "runtime/shaders")
else()
    set(openyammBgfxShaderDir "${OPENYAMM_RUNTIME_SHADER_DIR}")
endif()

target_compile_definitions(openyamm_game
    PRIVATE
        OPENYAMM_NO_DESKTOP_MAIN
        OPENYAMM_BGFX_SHADER_DIR="${openyammBgfxShaderDir}"
)

target_link_libraries(openyamm_game
    PRIVATE
        openyamm_core
        openyamm_engine
        imgui::imgui
        Threads::Threads
        yaml-cpp::yaml-cpp
        openyamm_monocypher
)

# The playthrough statistics' release key: a private source given at configure time (cmake/PlaythroughStatisticsKey.cmake).
target_include_directories(openyamm_game PRIVATE "${CMAKE_BINARY_DIR}/generated")
if (OPENYAMM_STATS_PRIVATE_KEY_SOURCE)
    target_sources(openyamm_game PRIVATE "${OPENYAMM_STATS_PRIVATE_KEY_SOURCE}")
endif()

target_compile_features(openyamm_game PRIVATE cxx_std_20)
add_dependencies(openyamm_game openyamm_runtime_shaders)
openyamm_target_link_ffmpeg(openyamm_game)

find_library(OPENYAMM_M_LIBRARY m)
if (OPENYAMM_M_LIBRARY)
    target_link_libraries(openyamm_game PRIVATE "${OPENYAMM_M_LIBRARY}")
endif()

find_library(OPENYAMM_ATOMIC_LIBRARY atomic)
if (OPENYAMM_ATOMIC_LIBRARY)
    target_link_libraries(openyamm_game PRIVATE "${OPENYAMM_ATOMIC_LIBRARY}")
endif()

if (OPENYAMM_BUILD_DESKTOP_EXECUTABLE)
    add_executable(openyamm
        app/DesktopMain.cpp
    )

    target_link_libraries(openyamm
        PRIVATE
            openyamm_game
            SDL3::SDL3
    )

    target_include_directories(openyamm
        PRIVATE
            ${CMAKE_SOURCE_DIR}
    )

    target_compile_features(openyamm PRIVATE cxx_std_20)

    if (APPLE)
        include(AppleBundle)
        openyamm_configure_apple_bundle(openyamm)
    endif()

    if (OPENYAMM_ENABLE_GPROF_SAMPLING)
        if (NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR NOT UNIX OR APPLE)
            message(FATAL_ERROR "OPENYAMM_ENABLE_GPROF_SAMPLING requires GNU C++ on Linux.")
        endif()

        target_link_options(openyamm
            PRIVATE
                -pg
                -no-pie
        )
    endif()

    if (WIN32)
        file(TO_CMAKE_PATH "${CMAKE_SOURCE_DIR}/packaging/windows/openyamm.ico" openyammWindowsIconPath)
        configure_file(
            "${CMAKE_SOURCE_DIR}/packaging/windows/openyamm.rc.in"
            "${CMAKE_CURRENT_BINARY_DIR}/openyamm.rc"
            @ONLY
        )
        target_sources(openyamm
            PRIVATE
                "${CMAKE_CURRENT_BINARY_DIR}/openyamm.rc"
        )
        set_target_properties(openyamm
            PROPERTIES
                WIN32_EXECUTABLE "$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>"
        )

        # OpenYAMM.exe of a versioned installation (packaging/UPDATER_PLAN.md 9.1): standard library and Windows only.
        add_executable(openyamm_launcher WIN32
            launcher/WindowsLauncher.cpp
            ${CMAKE_SOURCE_DIR}/engine/update/AppInstallation.cpp
            "${CMAKE_CURRENT_BINARY_DIR}/openyamm.rc"
        )
        target_include_directories(openyamm_launcher PRIVATE ${CMAKE_SOURCE_DIR})
        target_compile_features(openyamm_launcher PRIVATE cxx_std_20)
        if (MINGW)
            target_link_options(openyamm_launcher PRIVATE -municode)
        endif()
        set_target_properties(openyamm_launcher
            PROPERTIES
                OUTPUT_NAME OpenYAMM
                RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/launcher"
        )
    elseif (UNIX AND NOT IOS)
        # OpenYAMM of a versioned installation on Linux and macOS (packaging/UPDATER_PLAN.md 9.1): standard library
        # only.
        add_executable(openyamm_launcher
            launcher/UnixLauncher.cpp
            ${CMAKE_SOURCE_DIR}/engine/update/AppInstallation.cpp
        )
        target_include_directories(openyamm_launcher PRIVATE ${CMAKE_SOURCE_DIR})
        target_compile_features(openyamm_launcher PRIVATE cxx_std_20)
        set_target_properties(openyamm_launcher
            PROPERTIES
                OUTPUT_NAME OpenYAMM
                RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/launcher"
        )
    endif()

    if (UNIX AND NOT APPLE AND NOT OPENYAMM_STATIC_LIBSTDCXX)
        target_link_options(openyamm
            PRIVATE
                "-Wl,-rpath,$ORIGIN/../_deps/sdl3-build"
        )
    endif()

    if (OPENYAMM_STATIC_LIBSTDCXX)
        # Release packages need only the system's C library: libstdc++ of the build's newer compiler is not on older
        # distributions (packaging/check_linux_binary.sh).
        target_link_options(openyamm PRIVATE -static-libstdc++ -static-libgcc)
        target_link_options(openyamm_launcher PRIVATE -static-libstdc++ -static-libgcc)
    endif()
endif()

# Host-side preparation shares the runtime format/filtering code, without requiring a graphics context.
if (NOT CMAKE_CROSSCOMPILING)
    add_executable(openyamm_sprite_atlas_cook EXCLUDE_FROM_ALL
        ../tools/cook_sprite_atlases_main.cpp
        ../tools/SpriteAtlasEncode.cpp
        ../tools/TextureBlockEncode.cpp
        render/SpriteAtlasCook.cpp
        render/SpriteAtlasMipmaps.cpp)
    # The ASTC encoder is compiled into openyamm_bgfx (bimg's astc-encoder); tools/TextureBlockEncode.cpp calls it.
    target_include_directories(openyamm_sprite_atlas_cook PRIVATE ${CMAKE_SOURCE_DIR}
        ${OPENYAMM_BIMG_SOURCE_DIR}/3rdparty/astc-encoder/include)
    target_link_libraries(openyamm_sprite_atlas_cook PRIVATE openyamm_engine libzstd_static openyamm_atlas_encoders)
    add_executable(openyamm_model_texture_cook EXCLUDE_FROM_ALL
        ../tools/cook_model_textures_main.cpp
        ../tools/CookModelGeometry.cpp
        ../tools/TextureBlockEncode.cpp)
    target_include_directories(openyamm_model_texture_cook PRIVATE ${CMAKE_SOURCE_DIR}
        ${OPENYAMM_BIMG_SOURCE_DIR}/3rdparty/astc-encoder/include ${OPENYAMM_BGFX_SOURCE_DIR}/3rdparty)
    target_link_libraries(openyamm_model_texture_cook PRIVATE openyamm_engine libzstd_static openyamm_atlas_encoders)
    if (IS_DIRECTORY "${CMAKE_SOURCE_DIR}/assets_source/engine/sprites_new")
        add_custom_target(openyamm_cook_sprite_atlases
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/cook_sprite_atlases.py"
                --source "${CMAKE_SOURCE_DIR}/assets_source/engine/sprites_new"
                --output "${OPENYAMM_DEV_ASSETS_DIR}/engine/sprites_new"
                --profile desktop --cooker "$<TARGET_FILE:openyamm_sprite_atlas_cook>"
            DEPENDS openyamm_sprite_atlas_cook
            COMMENT "Preparing changed sprite atlas runtime pages"
            VERBATIM)
    endif()
    # Desktop asset cooks into assets_dev (openyamm_cook_assets): incremental, they redo only what changed (receipts
    # record each cook's COOK_REVISION/COOKER_REVISION, not the cooker binary) and run with every openyamm build unless
    # OPENYAMM_COOK_ON_BUILD is off. Android cooks only on demand: tools/cook_android.sh. The cooks need the
    # assets_source checkout; release checkouts package the committed cooked files.
    option(OPENYAMM_COOK_ON_BUILD "Run the desktop asset cooks (openyamm_cook_assets) with every openyamm build" ON)
    add_custom_target(openyamm_cook_assets COMMENT "Desktop asset cooks done")
    # World surface textures: the x4 sources in assets_source (tools/cook_surface_textures.py).
    if (IS_DIRECTORY "${CMAKE_SOURCE_DIR}/assets_source" AND IS_DIRECTORY "${OPENYAMM_DEV_ASSETS_DIR}/worlds")
        add_custom_target(openyamm_cook_surface_textures
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/cook_surface_textures.py" --profile desktop
                --sources "${CMAKE_SOURCE_DIR}/assets_source" --output "${OPENYAMM_DEV_ASSETS_DIR}"
                --cooker "$<TARGET_FILE:openyamm_model_texture_cook>"
            DEPENDS openyamm_model_texture_cook
            COMMENT "Cooking changed world surface textures"
            VERBATIM)
        add_dependencies(openyamm_cook_assets openyamm_cook_surface_textures)
    endif()
    # 3D models (tools/cook_models.py): source GLBs in assets_source cook into assets_dev (geometry passes, compressed
    # textures).
    if (IS_DIRECTORY "${CMAKE_SOURCE_DIR}/assets_source")
        add_custom_target(openyamm_cook_models
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/cook_models.py" --profile desktop
                --source "${CMAKE_SOURCE_DIR}/assets_source" --output "${OPENYAMM_DEV_ASSETS_DIR}"
                --cooker "$<TARGET_FILE:openyamm_model_texture_cook>"
            DEPENDS openyamm_model_texture_cook
            COMMENT "Cooking changed 3D models"
            VERBATIM)
        add_dependencies(openyamm_cook_assets openyamm_cook_models)
    endif()
    # Obsidian HUD art (sources in assets_source) and portrait face set atlases (tools/cook_ui_textures.py), cooked
    # into assets_dev for desktop.
    if (IS_DIRECTORY "${CMAKE_SOURCE_DIR}/assets_source" AND IS_DIRECTORY "${OPENYAMM_DEV_ASSETS_DIR}/engine/icons_x2")
        add_custom_target(openyamm_cook_ui_textures
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/cook_ui_textures.py"
                --assets "${OPENYAMM_DEV_ASSETS_DIR}" --cooker "$<TARGET_FILE:openyamm_model_texture_cook>"
            DEPENDS openyamm_model_texture_cook
            COMMENT "Cooking changed HUD art"
            VERBATIM)
        add_dependencies(openyamm_cook_assets openyamm_cook_ui_textures)
    endif()
    # Enhanced sky textures (sources in assets_source, tools/cook_sky_textures.py), cooked into assets_dev for desktop.
    if (IS_DIRECTORY "${CMAKE_SOURCE_DIR}/assets_source/engine/rendering/sky")
        add_custom_target(openyamm_cook_sky_textures
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/cook_sky_textures.py" --profile desktop
                --assets "${OPENYAMM_DEV_ASSETS_DIR}" --cooker "$<TARGET_FILE:openyamm_model_texture_cook>"
            DEPENDS openyamm_model_texture_cook
            COMMENT "Cooking changed sky textures"
            VERBATIM)
        add_dependencies(openyamm_cook_assets openyamm_cook_sky_textures)
    endif()
    if (OPENYAMM_COOK_ON_BUILD AND TARGET openyamm)
        add_dependencies(openyamm openyamm_cook_assets)
    endif()
    if (IS_DIRECTORY "${OPENYAMM_DEV_ASSETS_DIR}/engine/sprites_new")
        add_custom_target(openyamm_verify_sprite_atlases
            COMMAND "$<TARGET_FILE:openyamm_sprite_atlas_cook>"
                --verify "${OPENYAMM_DEV_ASSETS_DIR}/engine/sprites_new" desktop
            DEPENDS openyamm_sprite_atlas_cook
            COMMENT "Validating prebuilt sprite atlas runtime pages"
            VERBATIM)
        if (TARGET openyamm)
            add_dependencies(openyamm openyamm_verify_sprite_atlases)
        endif()
    endif()
endif()

target_link_libraries(openyamm_game PRIVATE libzstd_static)

# The region a large allocation comes from (engine/SwitchLargePool.cpp), as a switch rather than a constant. With it
# OFF the build is what this branch looked like before the region existed - no definition, no --wrap, every request
# straight to libc - which is the only way one binary can answer whether the region is what makes the world entry
# stall and the settings screen throw. The answer comes from a run, not from an argument about the layout.
option(OPENYAMM_LARGE_POOL "Reserve a region at startup and route large allocations through it" OFF)

if (OPENYAMM_SWITCH)
    # Public because main.cpp lives in the game library and is what calls initialize(): a translation unit compiled
    # without this definition sees the inline no-op and the region is never reserved.
    if (OPENYAMM_LARGE_POOL)
        target_compile_definitions(openyamm_engine PUBLIC OPENYAMM_SWITCH_LARGE_POOL=1)
    endif()

    # The size of the request that was refused, for every refusal that becomes an exception (engine/AllocationProbe.cpp).
    # Independent of the region above: with the region off this line is the only thing in the build that names a size.
    target_sources(openyamm_engine PRIVATE "${CMAKE_SOURCE_DIR}/engine/AllocationProbe.cpp")

    # libnx headers for the libraries, not just the executable: the memory probe reads the applet type and the
    # memory the console charges this process, and both live in <switch.h>. Without this include path every
    # translation unit outside app/SwitchMain.cpp sees no switch.h and the probe silently reports nothing.
    if (EXISTS "${DEVKITPRO}/libnx/include/switch.h")
        target_include_directories(openyamm_engine PUBLIC "${DEVKITPRO}/libnx/include")
        target_include_directories(openyamm_game PUBLIC "${DEVKITPRO}/libnx/include")
        # The bring-up probe is compiled out of a shipping build (SwitchTrace.h). Its memory reading is not a
        # breadcrumb: it is the only number that separates "the console ran out of RAM" from "something asked for
        # more than the console has", and the last two crashes at bgfx::init could be either.
        target_compile_definitions(openyamm_engine PUBLIC OPENYAMM_SWITCH_MEMORY_REPORT=1)
    endif()

    find_program(OPENYAMM_NACPTOOL nacptool REQUIRED PATHS "${DEVKITPRO}/tools/bin")
    find_program(OPENYAMM_ELF2NRO elf2nro REQUIRED PATHS "${DEVKITPRO}/tools/bin")

    add_executable(openyamm_switch
        app/SwitchMain.cpp
        # The chosen language's packs are fetched here, before the game starts; it is the only place in the Switch
        # build that talks to the content channel outside the injected bootstrap, and it needs that target's curl.
        app/SwitchLanguageContent.cpp
        # The port's own self-updater: it fetches the NRO the port's CI publishes, which is the only build that can
        # replace this one. It links curl, so it lives here and not in the game library.
        app/SwitchUpdater.cpp
    )

    target_link_libraries(openyamm_switch
        PRIVATE
            openyamm_game
            SDL3::SDL3
            # The updater reads the release GitHub answers with, and yaml-cpp reads JSON as YAML. Both the engine and
            # the game library link it PRIVATE, so its include directory stops there and this file would not compile
            # without naming it here.
            yaml-cpp::yaml-cpp
            nx
    )

    target_include_directories(openyamm_switch PRIVATE ${CMAKE_SOURCE_DIR})
    target_compile_features(openyamm_switch PRIVATE cxx_std_20)

    # Routing every allocation through the region is a link-time decision, not a source one: --wrap rewrites each
    # reference to these entry points in the objects and static libraries of this executable into __wrap_*, which is
    # where SwitchLargePool.cpp decides whether the request is big enough to need contiguous memory. Without the wraps
    # the region is compiled but never asked, and the failures it exists to prevent come back unchanged. The entry
    # points left out (posix_memalign, aligned_alloc) are safe to leave: a block libc allocated is only ever freed
    # through __wrap_free, which checks the range first and passes anything outside the region straight back.
    if (OPENYAMM_LARGE_POOL)
        target_link_options(openyamm_switch PRIVATE
            "-Wl,--wrap=malloc"
            "-Wl,--wrap=free"
            "-Wl,--wrap=calloc"
            "-Wl,--wrap=realloc"
            "-Wl,--wrap=memalign"
            "-Wl,--wrap=malloc_usable_size"
        )
    endif()

    # The refusal line for operator new: it catches std::bad_alloc where it is thrown, writes the size, and rethrows, so
    # the run ends the same way it always did and the log names the request. Not gated by the region - a build with the
    # region off has no other place that can say how big the request was.
    target_link_options(openyamm_switch PRIVATE
        "-Wl,--wrap=_Znwm"
        "-Wl,--wrap=_Znam"
        "-Wl,--wrap=_ZnwmRKSt9nothrow_t"
        "-Wl,--wrap=_ZnamRKSt9nothrow_t"
    )

    set_target_properties(openyamm_switch PROPERTIES OUTPUT_NAME "openyamm")

    target_compile_definitions(openyamm_switch PRIVATE
        "OPENYAMM_SWITCH_USER_DATA_DIR=\"${OPENYAMM_SWITCH_USER_DATA_DIR}\""
        "OPENYAMM_SWITCH_BUILD=${OPENYAMM_SWITCH_BUILD}"
        "OPENYAMM_SWITCH_VERSION=\"${OPENYAMM_SWITCH_VERSION}\""
        "OPENYAMM_SWITCH_REVISION=${OPENYAMM_SWITCH_REVISION}"
        "OPENYAMM_SWITCH_SHA=\"${OPENYAMM_SWITCH_SHA}\""
    )

    set(OPENYAMM_SWITCH_EFFECTIVE_ASSET_ROOT "${OPENYAMM_SWITCH_ASSET_ROOT}")
    if (NOT OPENYAMM_SWITCH_EFFECTIVE_ASSET_ROOT AND OPENYAMM_SWITCH_ROMFS_DIR)
        set(OPENYAMM_SWITCH_EFFECTIVE_ASSET_ROOT "romfs:/")
    endif()

    if (OPENYAMM_SWITCH_EFFECTIVE_ASSET_ROOT)
        target_compile_definitions(openyamm_switch PRIVATE
            "OPENYAMM_SWITCH_ASSET_ROOT=\"${OPENYAMM_SWITCH_EFFECTIVE_ASSET_ROOT}\""
        )
    endif()

    set(OPENYAMM_SWITCH_NACP "${CMAKE_BINARY_DIR}/OpenYAMM.nacp")
    set(OPENYAMM_SWITCH_NRO "${CMAKE_BINARY_DIR}/OpenYAMM.nro")

    add_custom_command(
        OUTPUT "${OPENYAMM_SWITCH_NACP}"
        COMMAND "${OPENYAMM_NACPTOOL}" --create "OpenYAMM" "OpenYAMM contributors" "${PROJECT_VERSION}" "${OPENYAMM_SWITCH_NACP}"
        DEPENDS openyamm_switch
        VERBATIM
    )

    set(OPENYAMM_SWITCH_NRO_FLAGS
        "--icon=${CMAKE_SOURCE_DIR}/switch/icon.jpg"
        "--nacp=${OPENYAMM_SWITCH_NACP}"
    )

    if (OPENYAMM_SWITCH_ROMFS_DIR)
        list(APPEND OPENYAMM_SWITCH_NRO_FLAGS "--romfsdir=${OPENYAMM_SWITCH_ROMFS_DIR}")
        target_compile_definitions(openyamm_switch PRIVATE OPENYAMM_SWITCH_ROMFS=1)

        if (NOT OPENYAMM_SWITCH_EFFECTIVE_ASSET_ROOT MATCHES "^romfs:")
            message(WARNING
                "Switch ROMFS is embedded but OPENYAMM_SWITCH_ASSET_ROOT is '${OPENYAMM_SWITCH_EFFECTIVE_ASSET_ROOT}'. "
                "The NRO will carry assets that the game may not read.")
        endif()
    endif()

    add_custom_command(
        OUTPUT "${OPENYAMM_SWITCH_NRO}"
        COMMAND "${OPENYAMM_ELF2NRO}" "$<TARGET_FILE:openyamm_switch>" "${OPENYAMM_SWITCH_NRO}"
            ${OPENYAMM_SWITCH_NRO_FLAGS}
        DEPENDS openyamm_switch "${OPENYAMM_SWITCH_NACP}"
        VERBATIM
    )

    add_custom_target(openyamm_switch_nro ALL DEPENDS "${OPENYAMM_SWITCH_NRO}")
endif()
