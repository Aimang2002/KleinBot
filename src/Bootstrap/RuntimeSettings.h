#ifndef RUNTIME_SETTINGS_H
#define RUNTIME_SETTINGS_H

#include "../Affect/AffectOptions.h"
#include "../Application/BotIdentity.h"
#include "../Application/MessageExecutionOptions.h"
#include "../ChatService/ChatOptions.h"
#include "../Configuration/SchemaConfig.h"
#include "../Memory/MemoryOptions.h"
#include "../Message/MessageOptions.h"
#include "../ModelApiCaller/DockOptions.h"
#include "../ModelApiCaller/ModelEndpointOptions.h"
#include "../ModelApiCaller/Voice/VoiceOptions.h"
#include "../Network/TransportConfig.h"
#include "../Perception/GlanceOptions.h"
#include "../WebFetch/WebFetchOptions.h"
#include "../WebSearch/WebSearchOptions.h"

#include <string>

struct ModelRuntimeSettings
{
    ModelEndpointOptions drawing;
    ModelEndpointOptions vision;
    ModelEndpointOptions worker;
};

struct StorageRuntimeSettings
{
    std::string conversationDatabase;
    std::string imageAssets;
};

struct WebUiSettings
{
    bool enabled = false;
    std::string bind = "127.0.0.1";
    int port = kDefaultWebUiPort;
    std::string accessToken;
};

struct RuntimeSettings
{
    int schemaVersion = 1;
    BotIdentity bot;
    ChatOptions chat;
    ModelRuntimeSettings models;
    VoiceOptions voice;
    MemoryOptions memory;
    AffectOptions affect;
    GlanceOptions glance;
    WebSearchOptions webSearch;
    WebFetchOptions webFetch;
    MessageOptions message;
    MessageExecutionOptions messageExecution;
    DockOptions dock;
    StorageRuntimeSettings storage;
    TransportConfig transport;
    WebUiSettings webUi;
    // 主动找管理员的提醒总开关（alerts.enabled，ADR-043）；活值，重载即生效
    bool alertsEnabled = true;
};

RuntimeSettings buildRuntimeSettings(const SchemaConfig &schema);

#endif
