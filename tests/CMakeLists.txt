add_executable(kleinbot_tests
    ActionTests.cpp
    AffectContractTests.cpp
    AtReplyBaselineTests.cpp
    AtReplySituationTests.cpp
    CapabilityBrokerTests.cpp
    CommandAdapterTests.cpp
    ConfigPanelServerTests.cpp
    ConfigReferenceHealthTests.cpp
    ConfigReloadTests.cpp
    ConfigReloaderTests.cpp
    ConfigRulesTests.cpp
    ConfigTemplateTests.cpp
    ConfigWriterTests.cpp
    ContextDigestTests.cpp
    ContinuousAtReplyTests.cpp
    ContinuousContextTests.cpp
    ConversationScopeTests.cpp
    ConversationSplitTests.cpp
    ConversationUndoTests.cpp
    CurlRequestControlTests.cpp
    DecisionPolicyTests.cpp
    DefaultPersonaTests.cpp
    DeliveryReceiptTests.cpp
    EngagementTests.cpp
    EngagementTurnTests.cpp
    EncodingTests.cpp
    EventRoutingTests.cpp
    FactIdentityTests.cpp
    FactsCardTests.cpp
    FirstTalkTests.cpp
    FsUtilTests.cpp
    GlanceTests.cpp
    GroupAssetTests.cpp
    GroupCardTests.cpp
    OpenAIImageParseTests.cpp
    GroupContextTests.cpp
    GroupContinuityTests.cpp
    GroupLineFormatTests.cpp
    GroupPresenceTests.cpp
    GroupListTests.cpp
    HealthAlertPumpTests.cpp
    HealthTests.cpp
    ImageGenerationTests.cpp
    ImagePlaceholderTests.cpp
    InboundCoalescerTests.cpp
    InboundDescriptionTests.cpp
    InboundHandlerTests.cpp
    JsonReadTests.cpp
    KnowledgeLedgerTests.cpp
    KnowledgeRecallTests.cpp
    LiveTests.cpp
    LogPrivacyTests.cpp
    MemoryOriginTests.cpp
    MemoryRecallTests.cpp
    MessageFailureTests.cpp
    ModelCatalogTests.cpp
    ModelEndpointResolverTests.cpp
    ModelFailoverTests.cpp
    ModelHealthTests.cpp
    ModelReferenceCheckTests.cpp
    LearningBacklogTests.cpp
    LearningReportTests.cpp
    LearningWritePathTests.cpp
    WriteQualityTests.cpp
    TraceabilityTests.cpp
    RecallBenchTests.cpp
    NonTextLabelsTests.cpp
    ModelReadinessTests.cpp
    ModelRegistryTests.cpp
    ModelUsageActionTests.cpp
    ModelUsageTests.cpp
    MultimodalRoutingTests.cpp
    NetworkAuthTests.cpp
    OneBotApiCallerTests.cpp
    OneBotEventTranslatorTests.cpp
    OutboundInfrastructureTests.cpp
    OutreachTests.cpp
    PerceptionChannelTests.cpp
    PersonCardTests.cpp
    PlatformTests.cpp
    ReflectionDumpTests.cpp
    ReflectionPlaceTests.cpp
    ReflectionTests.cpp
    ReplayDumpTests.cpp
    ReceiptHealthSinkTests.cpp
    ReminderCourierTests.cpp
    ReminderTests.cpp
    ReplyCheckTests.cpp
    RequestBodyTests.cpp
    ReplyClockTests.cpp
    ReplyConstraintsTests.cpp
    ReplyContextRoutingTests.cpp
    ReplyDecisionTests.cpp
    ReplyDeliveryTests.cpp
    ReplyImageTests.cpp
    ReplyMaterialTests.cpp
    SchemaUpgradeTests.cpp
    SelfDraftTests.cpp
    SelfPortraitTests.cpp
    ShadowDecisionTests.cpp
    RecentTimesTests.cpp
    StepGuardTests.cpp
    StorageFailureTests.cpp
    StorageIntegrationTests.cpp
    TaskSchedulerTests.cpp
    StoredTextTests.cpp
    TestDatabaseSync.cpp
    TextSplitTests.cpp
    TimerLoopTests.cpp
    TokenUsageTests.cpp
    ToolGuidanceTests.cpp
    ToolLoopTests.cpp
    ToolPolicyFilterTests.cpp
    TurnRecordTests.cpp
    TransportConfigTests.cpp
    TransportRetryTests.cpp
    TypingIndicatorTests.cpp
    VersionInfoTests.cpp
    VoiceTests.cpp
    WebFetchTests.cpp
    WebSearchTests.cpp
)

add_executable(transport_contract_driver TransportContractDriver.cpp)

kleinbot_enable_warnings(kleinbot_tests)
kleinbot_enable_warnings(transport_contract_driver)

target_link_libraries(kleinbot_tests
    PRIVATE
        kleinbot_core
        kleinbot_replay
        GTest::gtest_main
)
target_compile_definitions(kleinbot_tests PRIVATE
    KLEINBOT_REPLAY_SCENES_DIR="${PROJECT_SOURCE_DIR}/tools/replay/scenes"
    KLEINBOT_REFLECTION_SCENES_DIR="${PROJECT_SOURCE_DIR}/tools/replay/reflection-scenes")

# 面板页面测试依赖：GET / 从测试进程工作目录读取 panel.html；
# 独立目标 + 文件依赖，纯页面改动在增量构建时也会同步
add_custom_target(panel_page_sync_tests ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PROJECT_SOURCE_DIR}/src/WebUI/panel.html"
            "$<TARGET_FILE_DIR:kleinbot_tests>/panel.html"
    DEPENDS "${PROJECT_SOURCE_DIR}/src/WebUI/panel.html"
)
add_dependencies(kleinbot_tests panel_page_sync_tests)

target_link_libraries(transport_contract_driver PRIVATE kleinbot_core)

target_compile_features(kleinbot_tests PRIVATE cxx_std_17)
target_compile_features(transport_contract_driver PRIVATE cxx_std_17)

include(GoogleTest)
# 编译后不再立即运行测试程序列清单，改在 ctest 启动时收集，省掉每次编译末尾那一步
gtest_discover_tests(kleinbot_tests DISCOVERY_MODE PRE_TEST)

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(
        NAME TransportContractPython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/transport_contract_test.py
            --driver $<TARGET_FILE:transport_contract_driver>
    )
    # 各项检查互不依赖，多半在等时限到：分成几份同时跑
    set(transport_recovery_parts 4)
    foreach(part RANGE 1 ${transport_recovery_parts})
        add_test(
            NAME TransportRecoveryPython.${part}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/transport_recovery_test.py
                --driver $<TARGET_FILE:transport_contract_driver>
                --part ${part}/${transport_recovery_parts}
        )
    endforeach()
    add_test(
        NAME ArchitectureDependencyPython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/architecture_dependency_test.py
            --source-root ${PROJECT_SOURCE_DIR}/src
    )
    add_test(
        NAME ArchitectureDependencySelfTestPython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/architecture_dependency_test.py
            --self-test
    )
    add_test(
        NAME LogPrivacyPython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/log_privacy_test.py
            --source-root ${PROJECT_SOURCE_DIR}/src
    )
    add_test(
        NAME LogPrivacySelfTestPython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/log_privacy_test.py
            --self-test
    )
    add_test(
        NAME PanelTokenOutputPython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/panel_token_output_test.py
            --bot $<TARGET_FILE:KleinBot>
    )
    add_test(
        NAME ConsoleSymbolsPython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/console_symbols_test.py
            --nm ${CMAKE_NM}
            --console $<TARGET_FILE:kleinbot_console>
            --bot $<TARGET_FILE:KleinBot>
    )
    add_test(
        NAME ConsoleDialoguePython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/console_dialogue_test.py
            --console $<TARGET_FILE:kleinbot_console>
            --config-example ${PROJECT_SOURCE_DIR}/config.example.json
    )
    add_test(
        NAME AffectEvalStylePython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/affect_eval_style_test.py
            --script ${PROJECT_SOURCE_DIR}/scripts/affect_eval/style.py
    )
    add_test(
        NAME AffectEvalOutcomesPython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/affect_eval_outcomes_test.py
            --script ${PROJECT_SOURCE_DIR}/scripts/affect_eval/outcomes.py
    )
    add_test(
        NAME AffectEvalReplayPython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/affect_eval_replay_test.py
            --script ${PROJECT_SOURCE_DIR}/scripts/affect_eval/replay.py
    )
    add_test(
        NAME AffectEvalProbePython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/affect_eval_probe_test.py
            --script ${PROJECT_SOURCE_DIR}/scripts/affect_eval/probe.py
    )
    add_test(
        NAME AffectEvalExportPython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/affect_eval_export_test.py
            --script ${PROJECT_SOURCE_DIR}/scripts/affect_eval/export_today.py
    )
    add_test(
        NAME AffectEvalReflectProbePython
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/affect_eval_reflect_probe_test.py
            --script ${PROJECT_SOURCE_DIR}/scripts/affect_eval/reflect_probe.py
    )
else()
    message(WARNING "Python3 not found; Python contract tests will not be registered")
endif()
