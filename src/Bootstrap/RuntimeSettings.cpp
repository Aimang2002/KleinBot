#include "RuntimeSettings.h"

#include <algorithm>
#include <limits>
#include <thread>

namespace
{
    // configPath 记成来源：直连形态出了问题就该去改这一项；只填模型名的注册表形态在
    // 调用时被 resolveEndpoint 换成注册表那一项的来源
    ModelEndpointOptions mapModel(const ModelEndpointSchema &schema, const std::string &configPath)
    {
        return {schema.model, schema.endpoint, schema.apiKey, schema.apiStandard,
                "配置 " + configPath};
    }

    TransportConfig mapTransport(const CommunicationSchema &communication)
    {
        TransportConfig result;
        result.connectTimeoutMs = communication.connectTimeoutMs;
        result.requestTimeoutMs = communication.requestTimeoutMs;
        result.maxBodyBytes = communication.maxBodyBytes;

        const TransportProfileSchema &profile = communication.activeProfile;
        if (profile.type == "forward_websocket")
        {
            result.mode = TransportMode::ForwardWebSocket;
            result.forwardWebSocket.host = profile.host;
            result.forwardWebSocket.port = std::to_string(profile.port);
            result.forwardWebSocket.path = profile.path;
            result.forwardWebSocket.authToken = profile.accessToken;
        }
        else if (profile.type == "reverse_websocket")
        {
            result.mode = TransportMode::ReverseWebSocket;
            result.reverseWebSocket.bindHost = profile.host;
            result.reverseWebSocket.bindPort = profile.port;
            result.reverseWebSocket.path = profile.path;
            result.reverseWebSocket.authToken = profile.accessToken;
        }
        else
        {
            result.mode = TransportMode::Http;
            result.http.apiBaseUrl = profile.apiBaseUrl;
            result.http.apiAuthToken = profile.apiAccessToken;
            result.http.eventBindHost = profile.eventBindHost;
            result.http.eventBindPort = profile.eventBindPort;
            result.http.eventPath = profile.eventPath;
            result.http.eventAuthToken = profile.eventAccessToken;
            result.http.eventSignatureSecret = profile.eventSecret.empty()
                                                   ? profile.eventAccessToken
                                                   : profile.eventSecret;
        }
        return result;
    }
}

MessageExecutionOptions mapMessageExecution(const ChatSchema &chat)
{
    // 队列容量与空闲超时使用 MessageExecutionOptions 的内部定值，仅线程数来自配置
    MessageExecutionOptions result;
    if (chat.workerThreads.has_value())
    {
        result.initialWorkerThreads = *chat.workerThreads;
        result.maxWorkerThreads = *chat.workerThreads;
        result.dynamicScaling = false;
        return result;
    }

    const std::size_t detected = std::thread::hardware_concurrency();
    result.initialWorkerThreads = detected == 0 ? 4 : detected;
    if (result.initialWorkerThreads > std::numeric_limits<std::size_t>::max() / 4U)
        result.maxWorkerThreads = std::numeric_limits<std::size_t>::max();
    else
        result.maxWorkerThreads = result.initialWorkerThreads * 4U;
    result.dynamicScaling = true;
    return result;
}

RuntimeSettings buildRuntimeSettings(const SchemaConfig &schema)
{
    RuntimeSettings result;
    result.schemaVersion = schema.schemaVersion;
    result.bot = {schema.bot.id, schema.bot.managerId, schema.bot.name, schema.bot.aliases};
    result.chat = {
        schema.chat.defaultModel,
        schema.chat.temperature,
        schema.chat.frequencyPenalty,
        schema.chat.presencePenalty,
        schema.chat.maxMessageTokens,
        schema.chat.messageSurvivalSeconds};
    result.messageExecution = mapMessageExecution(schema.chat);
    result.models.drawing = mapModel(schema.models.drawing, "models.drawing");
    result.models.vision = mapModel(schema.models.vision, "models.vision");
    result.models.worker = mapModel(schema.models.worker, "models.worker");
    result.voice = {
        schema.voice.enabled,
        schema.voice.host,
        schema.voice.port,
        schema.voice.referenceAudioPath,
        schema.voice.referenceText};
    result.memory = {
        schema.memory.enabled,
        schema.memory.model,
        schema.memory.batchTurns,
        schema.memory.idleMinutes,
        schema.memory.recallLimit};
    result.affect = {schema.affect.enabled, schema.affect.policy, schema.affect.enforce,
                     schema.affect.judgeModel};
    result.glance = {schema.glance.enabled, schema.glance.perGroupPerMinute};
    result.alertsEnabled = schema.alerts.enabled;
    result.webSearch = {
        schema.webSearch.enabled,
        schema.webSearch.provider,
        schema.webSearch.endpoint,
        schema.webSearch.apiKey,
        schema.proxy,
        schema.webSearch.searchDepth,
        schema.webSearch.maxResults,
        schema.webSearch.maxContentChars,
        schema.webSearch.maxResponseBytes,
        schema.webSearch.connectTimeoutMs,
        schema.webSearch.requestTimeoutMs};
    result.webFetch = {
        schema.webFetch.enabled,
        schema.webFetch.maxContentChars,
        schema.webFetch.maxResponseBytes,
        schema.webFetch.connectTimeoutMs,
        schema.webFetch.requestTimeoutMs,
        schema.webFetch.cacheTtlSeconds,
        schema.webFetch.cacheMaxEntries,
        schema.proxy};
    result.message = {
        result.bot,
        schema.bot.groupChatEnabled};
    result.dock.proxy = schema.proxy;
    result.storage = {schema.storage.conversationDatabase, schema.storage.imageAssets};
    result.transport = mapTransport(schema.communication);
    result.webUi = {schema.webUi.enabled, schema.webUi.bind,
                    schema.webUi.port, schema.webUi.accessToken};
    return result;
}
