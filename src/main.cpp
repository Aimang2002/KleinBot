#include <iostream>
#include <sstream>
#include <random>
#include <thread>
#include <atomic>
#include <cstdlib>
#include <csignal>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>
#include <curl/curl.h>
#include "Application/EventRouter.h"
#include "Application/InboundCoalescer.h"
#include "Port/ToolNames.h"
#include "Bootstrap/ConfigReloader.h"
#include "Bootstrap/ConfigSnapshotStore.h"
#include "Bootstrap/LiveSettings.h"
#include "Bootstrap/RuntimeSettings.h"
#include "Configuration/ConfigLoader.h"
#include "Configuration/ConfigTemplate.h"
#include "Configuration/ModelReferenceCheck.h"
#include "Message/ConversationReach.h"
#include "Message/ConversationSplit.h"
#include "Message/Message.h"
#include "Log/Log.h"
#include "Log/LogText.h"
#include "MessageQueue/InboundMessageQueue.h"
#include "src/Network/MyReverseWebSocket.h"
#include "src/Network/MyWebSocket.h"
#include "Network/OneBotHttpTransport.h"
#include "Network/HttpApiChannel.h"
#include "Network/TransportConfig.h"
#include "Network/WebSocketApiChannel.h"
#include "Network/DeliveryReceiptRegistry.h"
#include "Application/DeliveryReceiptFanout.h"
#include "Perception/SelfMessageReceiptSink.h"
#include "Application/CapabilityBroker.h"
#include "Application/TypingIndicator.h"
#include "Event/FriendRequestNotifier.h"
#include "WebUI/ConfigPanelServer.h"
#include "Affect/BaselinePolicy.h"
#include "Affect/DecisionRecorder.h"
#include "Affect/DecisionStore.h"
#include "Affect/FactsCard.h"
#include "Affect/JudgePolicy.h"
#include "Affect/KnowledgeLedger.h"
#include "Affect/SwitchingPolicy.h"
#include "Persistence/ReminderStore.h"
#include "Persistence/LearningBacklog.h"
#include "Persistence/ModelUsageStore.h"
#include "Port/UsageLabels.h"
#include "Reminder/ReminderService.h"
#include "Perception/PerceptionChannel.h"
#include "Perception/PerceptionStore.h"
#include "Perception/GroupContextStore.h"
#include "Perception/ReflectionService.h"
#include "Perception/GroupContextService.h"
#include "Perception/EngagementService.h"
#include "Perception/GlanceService.h"
#include "Perception/GroupListService.h"
#include "MessageSender/QueuedMessageSender.h"
#include "MessageQueue/OutboundMessageQueue.h"
#include "Port/OutboundMessage.h"
#include "Version/VersionInfo.h"
#include "Protocol/OneBot/OneBotEventTranslator.h"
#include "Protocol/OneBot/OneBotMessageEncoder.h"
#include "Protocol/OneBot/OneBotEventDecoder.h"
#include "ChatService/ChatService.h"
#include "Tool/ToolRegistry.h"
#include "Tool/GetTimeTool.h"
#include "Tool/LeaveTopicTool.h"
#include "Tool/UpdateGroupCardTool.h"
#include "Tool/SendVoiceTool.h"
#include "Tool/ActionTool.h"
#include "Action/GetCurrentModelAction.h"
#include "Action/AdminControlAction.h"
#include "Command/AdminCommand.h"
#include "Action/KnowledgeAction.h"
#include "Action/PersonCardAction.h"
#include "Action/ConsolidateAction.h"
#include "Action/ReflectAction.h"
#include "Command/GeneratePictureCommand.h"
#include "Command/HelpCommand.h"
#include "Command/ModelListCommand.h"
#include "Command/QueryModelCommand.h"
#include "Command/RemoveContextCommand.h"
#include "Command/ResetChatCommand.h"
#include "Command/ResetContextCommand.h"
#include "Command/SearchSongsCommand.h"
#include "Command/SetSoulCommand.h"
#include "Command/SwitchModelCommand.h"
#include "Tool/ReadPersonCardTool.h"
#include "Tool/RecallConversationTool.h"
#include "Action/WebSearchAction.h"
#include "Action/WebFetchAction.h"
#include "Action/SetReminderAction.h"
#include "Action/ListRemindersAction.h"
#include "Action/CancelReminderAction.h"
#include "WebSearch/TavilySearchProvider.h"
#include "Tool/GenerateImageTool.h"
#include "Tool/InspectImageTool.h"
#include "Tool/SendImageTool.h"
#include "ModelApiCaller/ModelHealth.h"
#include "ModelApiCaller/Voice/Voice.h"
#include "ModelApiCaller/ModelEndpointResolver.h"
#include "Persistence/ConversationStore.h"
#include "Asset/ImageAssetStore.h"
#include "Memory/MemoryService.h"
#include "Memory/GroupCard.h"
#include "Memory/PersonCard.h"
#include "utils/KeyedTaskScheduler.h"
#include "utils/LocalDate.h"
#include "utils/StepGuard.h"
#include "Bootstrap/ConfigReferenceHealth.h"
#include "Bootstrap/HealthAlertPump.h"
#include "Event/DailyGreeting.h"
#include "Health/HealthAggregator.h"
#include "Health/HealthProfileRegistry.h"
#include "MessageSender/ReceiptHealthSink.h"
#include "Outreach/OutreachOutbox.h"
#include "Outreach/OutreachSourceRegistry.h"

namespace
{
volatile std::sig_atomic_t receivedSignal = 0;

void signalHandler(int signal)
{
	if (receivedSignal != 0)
		std::_Exit(128 + signal);
	receivedSignal = signal;
}


void logConfigDiagnostics(const std::vector<ConfigDiagnostic> &diagnostics)
{
	for (const ConfigDiagnostic &diagnostic : diagnostics)
	{
		const std::string message = configSeverityName(diagnostic.severity) + ": " +
			diagnostic.path + " - " + diagnostic.message;
		if (diagnostic.severity == ConfigSeverity::Fatal || diagnostic.severity == ConfigSeverity::Error)
			LOG_ERROR(message);
		else if (diagnostic.severity == ConfigSeverity::Warning || diagnostic.severity == ConfigSeverity::FeatureDisabled)
			LOG_WARNING(message);
		else
			LOG_INFO(message);
	}
}

bool sleepWhileRunning(const std::atomic<bool> &running, std::chrono::milliseconds duration)
{
	const auto deadline = std::chrono::steady_clock::now() + duration;
	while (running.load() && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	return running.load();
}

}

// 主动消息出口与自检的接线（ADR-043）：轮询线程每轮要用的汇总器与出口，
// 以及配置引用自检的只读输入。引用的都是 main 作用域里的栈对象，
// 线程在它们之后启动、在它们之前收
struct AlertsWiring
{
	HealthAggregator &health;
	OutreachOutbox &outbox;
	ConfigReferenceHealth &configHealth;
	ConfigSnapshotStore &configStore;
	ModelRegistry &models;
	const Live<bool> &enabled; // alerts.enabled：关掉时汇总器只累积样本、不推进报警状态
};

// 配置引用多久查一次（秒）：与启动检查同一口径，注册表为空时这一轮直接跳过
constexpr std::int64_t kConfigReferenceCheckSeconds = 300;
// 过期的模型调用明细多久清一次（秒）：保留期按天算，不必每轮都清
constexpr std::int64_t kModelCallPruneSeconds = 3600;

// 会话标识的写法只在平台边缘定义；别的模块要标明“属于哪个会话”时，拿到的是这个函数或它给出的文字
std::string conversationIdOf(ConversationKind kind, std::uint64_t number)
{
	return number == 0 ? std::string() : onebot::conversationId({kind, number});
}

// 子线程
void pollingThread(ChatService &chatService, MessageSenderPort &sender,
				   ReminderService &reminders, CapabilityBroker &capabilities,
				   PerceptionChannel &perception, GroupContextStore *groupContext,
				   GroupListService *groupList,
				   GroupContextService &groupContextService,
				   EngagementService &engagement, ImageAssetStore &groupAssets,
				   affect::ReflectionService &reflection,
				   uint64_t managerId, const AlertsWiring &alerts,
				   ModelUsageStore &modelUsage, const std::atomic<bool> &running)
{
	// 每个独立步骤各包一层：一步出异常只跳过这一步，后面的照常跑
	StepGuard guard("定时线程");
	// 启动后立刻查第一次，之后每 kConfigReferenceCheckSeconds 一次
	std::int64_t nextConfigCheck = 0;
	std::int64_t nextModelCallPrune = 0;
	while (running.load())
	{
		std::time_t now = std::time(nullptr);
		// 能力探测：未就绪时尝试（失败 60s 冷却），就绪后此处是无害的快速返回
		guard.run("能力探测", [&] { capabilities.poll(static_cast<std::int64_t>(now)); });
		const std::tm local_time = localTimeOf(now);
		if (managerId != 0 && local_time.tm_hour == 8 && local_time.tm_min == 0 && local_time.tm_sec < 4)
		{
			// 投到出口，由出口在 flush 时用她的口吻渲染（Persona）。触发窗口有 3 秒、轮询每 3 秒
			// 一轮，可能命中两次；出口对该主题的 1 小时冷却保证一天只发一条。
			// 生成失败时出口记一条 WARNING 并跳过（不发空消息，也不把错误文案发给管理员）
			guard.run("每日早安", [&] {
				LOG_INFO("每日早安即将发送，亲爱的管理员，早上好。");
				alerts.outbox.post(OutreachNotice{daily_greeting::kOutreachSourceId,
											   daily_greeting::kTopic, daily_greeting::kPrompt, {}});
			});
		}

		// 配置引用自检（ADR-043）：每 5 分钟一次、启动后立刻一次。修好之后同一批键会上报 ok，
		// 汇总器据此发“已恢复”。注册表为空时函数内部跳过（口径同启动检查）
		const std::int64_t loopNow = static_cast<std::int64_t>(now);
		if (loopNow >= nextConfigCheck)
		{
			nextConfigCheck = loopNow + kConfigReferenceCheckSeconds;
			guard.run("配置引用自检", [&] {
				const std::shared_ptr<const ConfigSnapshot> configSnapshot = alerts.configStore.current();
				alerts.configHealth.poll(*configSnapshot->schema, alerts.models.modelNames());
			});
		}

		// 到期提醒：逐条经模型以人格口吻渲染后私聊送达，模型失败时兜底直发原文。
		// 每条各自是一步：一条出异常不耽误其它几条
		std::vector<DueEvent> dueReminders;
		guard.run("取出到期提醒", [&] { dueReminders = reminders.popDue(nowSeconds()); });
		for (const DueEvent &due : dueReminders)
		{
			const bool handedOver = guard.run("送达提醒 id=" + std::to_string(due.id), [&] {
				std::string prompt = "现在是" + formatLocal(nowSeconds()) +
									 "。你之前收到用户的委托：" + due.content +
									 "。请把这个提醒转达给用户，简短自然。";
				if (due.late)
					prompt += "该提醒已错过原定触发时间（" + formatLocal(due.scheduled_at) +
							  "），请向用户说明这一点并致歉。";
				LOG_INFO("提醒到期：id=" + std::to_string(due.id) + "，user_id=" +
						 std::to_string(due.user_id));
				std::string response = chatService.replyInCharacter(
					due.user_id, prompt, "提醒", conversationIdOf(ConversationKind::Direct, due.user_id));
				if (response.empty())
				{
					LOG_WARNING("提醒渲染失败，兜底直发原文：id=" + std::to_string(due.id));
					response = "提醒（原定 " + formatLocal(due.scheduled_at) + "）：" + due.content;
				}
				sender.deliver(OutboundDelivery{
					DirectMessageTarget{std::to_string(due.user_id)}, TextMessage{response},
					std::nullopt, due.correlation_id});
			});
			// 途中出了异常就不会有回执，这里替它说明没送到，稍后重试
			if (!handedOver)
				guard.run("提醒放回重试", [&] { reminders.reportFailure(due); });
		}

		// 观察通道亲密度落库（T7）：内部节流，30s 间隔或累计 delta≥100 才真正写
		guard.run("观察通道落库", [&] { perception.flushDue(nowSeconds()); });
		// 群内容库 TTL 清理（T7b）：删除 24h 前的消息行（镜像+磁盘）；关闭时无库
		if (groupContext != nullptr)
			guard.run("群内容库清理", [&] { groupContext->prune(nowSeconds()); });
		// 群资产库清理（ADR-019）：与群内容缓冲同规则——24h TTL + 每群 300 张，文件一并删
		guard.run("群资产库清理", [&] { groupAssets.prune(nowSeconds(), 24 * 60 * 60, 300); });
		// 模型调用明细清理：只清过了保留期的按次明细，按天累加的用量不动
		if (loopNow >= nextModelCallPrune)
		{
			nextModelCallPrune = loopNow + kModelCallPruneSeconds;
			guard.run("模型调用明细清理", [&] { modelUsage.pruneCalls(); });
		}
		// 群列表刷新（T7c）：OneBot 就绪后拉取，失败冷却重试；关闭时无服务
		if (groupList != nullptr)
			guard.run("群列表刷新", [&] { groupList->poll(static_cast<std::int64_t>(now)); });
		// 话题会话 pump（意志层 v2）：硬后盖 + 保留期清扫 + lull 轮次触发
		guard.run("话题会话检查", [&] { engagement.pump(nowSeconds()); });
		// 回想（经历层 E3）：60s 节流，到期的群入队，模型调用在回想服务自己的线程上
		guard.run("回想到期检查", [&] { reflection.pump(nowSeconds()); });

		// 自检产出（ADR-043）：汇总器只产出事件，由这个边缘小函数变成出口的消息。
		// alerts.enabled 关着时它不 collect——汇总器只累积样本，不推进报警/恢复状态，
		// 重新打开后按窗口照常判定（该报的补报）
		guard.run("自检产出", [&] {
			health_alert_pump::pumpHealthAlerts(alerts.health, alerts.outbox,
												*alerts.enabled.get(), loopNow);
		});
		// 出口统一发送：每轮一轮，不新开线程（去重、限额、合并、Persona 渲染都在这里）
		guard.run("主动消息发送", [&] { alerts.outbox.flush(loopNow); });

		sleepWhileRunning(running, std::chrono::seconds(3));
	}
	LOG_INFO("定时任务线程已退出");
}

// 子线程
void workingThread(Message &messageClass, EventRouter &eventRouter,
				   PerceptionChannel &perception, GroupContextService &groupContext,
				   InboundMessage data, std::size_t maxMessageTokens,
				   const std::string &burstNote = {})
{
	// notice/request 事件：不过消息过滤，按 key 路由给已注册 handler（v2.4.1 T6 起有订阅者）
	if (data.post_type != "message")
	{
		eventRouter.dispatch(data);
		return;
	}

	// UTF-8 下 1 汉字 ≈ 3 字节；OpenAI 分词器以汉字数计 token，这里按 3 倍粗略放宽上限
	if (data.payload_size_bytes >
		(maxMessageTokens * 3))
	{
		if (data.message_type == "group" && !messageClass.messageFilter(data))
		{
			LOG_INFO("群消息且非AT消息触发的错误警告，该消息将会不会被处理和发送...");
			return;
		}
		messageClass.sendError(data, "系统提示：消息长度超过最大限度，请减少单次发送的字符数量...");
		return;
	}

	// 群内容入库（T7b）：白名单群的 @ 与非 @ 消息都是群内容（超长的刷屏
	// 分支已在上文 return，不计入库）；服务内部有开关/白名单/群聊三重门控。
	// 例外：会被当作 #命令 处理的消息不是群聊内容，不入库也不喂话题会话
	// （否则 "@她 #坏" 会被会话当成点名而多回一句，2026-10-28）
	// 过滤只做一次：群聊开关是活值，同一条消息的入库判断与回应判断用同一个结果
	const bool accepted = messageClass.messageFilter(data);
	const bool command = accepted && messageClass.isCommand(data);
	if (!command)
		groupContext.observe(data);

	if (!accepted)
	{
		// 非 @ 群消息等过滤失败路径：观察通道只看不说（T7，白名单外/关闭时内部 no-op）
		perception.observeMessage(data);
		return;
	}

	// @bot 已处理消息进互动计数
	perception.observeInteraction(data);
	messageClass.handleMessage(data, burstNote);
}

void resourceCleanup(std::atomic<bool> &running, KeyedTaskScheduler &messageWorkers,
					 GlanceService &glanceService, MemoryService &memoryService,
					 affect::ReflectionService &reflectionService,
					 std::thread &timingThread, std::thread &transportThread,
					 std::thread &panelThread)
{
	running.store(false);
	LOG_INFO("正在停止消息执行器并等待活动任务退出...");
	messageWorkers.shutdown();
	LOG_INFO("消息执行器已退出");
	// 群聊瞥视（R1.1）：观察入队已随消息执行器停止；丢弃 pending，进行中的视觉
	// HTTP 已随 running=false 取消，worker 返回后不写回
	LOG_INFO("正在等待群聊瞥视服务退出...");
	glanceService.shutdown();
	LOG_INFO("群聊瞥视服务已退出");
	LOG_INFO("正在等待长期记忆服务退出...");
	memoryService.shutdown();
	LOG_INFO("长期记忆服务已退出");
	// 回想（经历层 E3）：丢弃排队的群，进行中的模型调用已随 running=false 取消
	LOG_INFO("正在等待回想服务退出...");
	reflectionService.shutdown();
	LOG_INFO("回想服务已退出");

	if (timingThread.joinable())
	{
		LOG_INFO("正在等待定时任务线程退出...");
		timingThread.join();
	}
	if (transportThread.joinable())
	{
		LOG_INFO("正在等待通信线程退出...");
		transportThread.join();
	}
	if (panelThread.joinable())
	{
		LOG_INFO("正在等待配置面板线程退出...");
		panelThread.join();
	}
	LOG_INFO("资源回收完成，Klein 已安全退出");
}

void init(int schemaVersion)
{

#if defined(__WIN32) || defined(__WIN64)
	std::system("chcp 65001");
#endif

	// LOGO
	std::string Klein_logo = R"( -------------------------------------------
| ██╗  ██╗ ██╗      ███████╗ ██╗ ███╗   ██╗ |
| ██║ ██╔╝ ██║      ██╔════╝ ██║ ████╗  ██║ |
| █████╔╝  ██║      █████╗   ██║ ██╔██╗ ██║ |
| ██╔═██╗  ██║      ██╔══╝   ██║ ██║╚██╗██║ |
| ██║  ██╗ ███████╗ ███████╗ ██║ ██║ ╚████║ |
| ╚═╝  ╚═╝ ╚══════╝ ╚══════╝ ╚═╝ ╚═╝  ╚═══╝ |
 -------------------------------------------)";

	std::cout << "\033[32m" << "\n"
			  << Klein_logo << "\n"
			  << "\033[0m" << std::endl; // 显示logo

	LOG_INFO("当前Klein版本：" + VersionInfo::versionString());
	LOG_INFO("当前配置Schema版本：" + std::to_string(schemaVersion));
}

// 令牌本身不打印：标准输出常被重定向到文件，谁能看日志谁就能改配置
void logPanelAccess(const WebUiSettings &webUi, const std::string &configPath)
{
	// 面板未启用或令牌为空时面板本身不会启动
	if (!webUi.enabled || webUi.accessToken.empty())
		return;
	LOG_INFO("Web 配置面板：http://" + webUi.bind + ":" + std::to_string(webUi.port) + "/");
	LOG_INFO("面板访问令牌在配置文件 " + configPath +
			 " 的 webui.access_token 里（那里写的是 from_env 时，在它指定的环境变量里）");
}

int main(int argc, char **argv)
{
	std::signal(SIGINT, signalHandler);
	std::signal(SIGTERM, signalHandler);
	std::atomic<bool> running{true};

	std::string configPath = ".config.json";
	bool checkConfigOnly = false;
	for (int index = 1; index < argc; ++index)
	{
		const std::string argument = argv[index];
		if (argument == "--version" || argument == "-V")
		{
			std::cout << VersionInfo::summary() << std::endl;
			return 0;
		}
		else if (argument == "--check-config")
			checkConfigOnly = true;
		else if (argument == "--config" && index + 1 < argc)
			configPath = argv[++index];
		else
		{
			std::cerr << "未知参数或缺少参数值：" << argument << std::endl;
			return -1;
		}
	}

	// libcurl 的全局初始化要在只有一个线程时做：日志线程在写第一条日志时就起来了，所以放在它前面
	if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
	{
		std::cerr << "libcurl 初始化失败，程序无法启动" << std::endl;
		return -1;
	}

	std::string bootstrapToken;
	if (ConfigTemplate::createIfMissing(configPath, bootstrapToken))
	{
		LOG_INFO("首次运行：已生成默认配置文件 " + configPath);
		// 紧跟着生成打印：带 --check-config 首次运行时后面就退出了，下一次启动已经不算首次
		LOG_INFO("面板访问令牌（只在生成时显示这一次）：" + bootstrapToken);
		LOG_WARNING("默认配置为占位骨架，请通过面板或直接编辑文件补全机器人 QQ、默认模型与通信配置后重启。");
	}

	ConfigLoader configLoader;
	ConfigLoadResult loadResult = configLoader.loadFile(configPath);
	logConfigDiagnostics(loadResult.diagnostics);
	if (!loadResult.canStart())
	{
		LOG_FATAL("配置加载失败，程序无法安全启动");
		Log::getInstance().shutdown();
		return -1;
	}
	const std::shared_ptr<const SchemaConfig> schema = loadResult.config;
	if (checkConfigOnly)
	{
		LOG_INFO("配置校验通过：" + configPath);
		Log::getInstance().shutdown();
		return 0;
	}
	ConfigSnapshotStore configStore(configPath, schema);
	const std::shared_ptr<const ConfigSnapshot> startupSnapshot = configStore.current();
	const RuntimeSettings &settings = startupSnapshot->runtime;
	// 活值集合与唯一的“重载并应用”入口（ADR-023）：声明在所有服务之前、最后析构。
	// #刷新配置文件 与面板保存都经 configReloader；规则表里带应用函数的行在重载成功后
	// 把新值换进 liveSettings，反馈按规则表如实列出已生效与需重启的键
	LiveSettings liveSettings(settings);
	ConfigReloader configReloader(configStore, liveSettings);
	init(settings.schemaVersion);
	const TransportConfig &transportConfig = settings.transport;
	LOG_INFO("当前通信模式：" + transportModeDisplayName(transportConfig.mode) +
	         "（配置值 " + transportModeName(transportConfig.mode) + "）");
	logPanelAccess(settings.webUi, configPath);
	ModelRegistry models(kModelRegistryPath);
	// 配置引用的模型名对照注册表（启动）：硬引用 LOG_ERROR、软引用 LOG_WARNING，
	// 只记录、不阻止启动。注册表一个模型都没有（首次部署还没建表）时不重复刷：
	// ModelRegistry 构造时已提示去面板添加，这里没有可对照的名字
	{
		const std::vector<std::string> registeredModels = models.modelNames();
		if (!registeredModels.empty())
			logConfigDiagnostics(checkModelReferences(*configStore.current()->schema,
													  registeredModels));
	}
	const std::string &dbPath = settings.storage.conversationDatabase;
	ConversationStore conversationStore(dbPath);
	// M1 决策记录（影子）：默认关闭；开启后写决策/执行/反馈表。记录本身不改变回应行为
	//（affect.enabled 另外打开群聊两条路径的事实卡，见下方 deployerFacts）。
	// 稳定外壳（ADR-023）：决策库与记录器始终构造，affect.enabled 是活值，记录器每次问它；
	// 决策库延迟打开——第一次在 enabled 为真时需要记录才打开并建表，没启用过就没有决策表。
	// 打开失败时回退到不记录（只试一次）
	affect::DecisionStore decisionStore(dbPath);
	affect::DecisionRecorder decisionRecorder(decisionStore, liveSettings.affect);
	if (settings.affect.enabled)
	{
		// 启动时就开着：当场打开，启动日志如实反映
		if (decisionRecorder.enabled())
			LOG_INFO("心境决策记录已启用（M1 影子：记录本身不改变回应）");
		else
			LOG_WARNING("心境决策记录启用失败：决策库不可用，已回退到不记录");
	}
	ImageAssetStore imageAssetStore(dbPath, settings.storage.imageAssets);
	// 群资产库（ADR-019）：同一实现的第二个实例——表 group_image_assets、id 前缀 gimg_、
	// owner=群号、文件在 image_assets/group/。群里的图片（任何人发的、她生成的）只在
	// 这里存 24h/每群 300 张，随 pollingThread 清理；永不进个人库。恒构造：任何群的 @
	// 回复都需要它，不依赖观察通道开关
	ImageAssetStore groupImageAssets(dbPath, settings.storage.imageAssets + "/group",
									 "group_image_assets", "gimg_");
	ReminderStore reminderStore(dbPath);
	// 构造即重建内存队列：24 小时内漏触发的提醒会补发，超窗的滚动或丢弃
	ReminderService reminderService(reminderStore);
	// 默认人格来自 source/soul.md，用户人格持久化在会话库 user_persona 表；
	// chat 组配置持活值（ADR-023），重载后下一次请求即用新值
	UserSessionService userSession(models, conversationStore, liveSettings.bot, liveSettings.chat,
	                                "source/soul.md");
	// 自检（ADR-043）：健康档案与汇总器。阈值由注册者在组合根给出（这里是唯一的“边缘注册处”），
	// 核心只按数值判断。声明在 Dock 之前：Dock 持它的指针，先于它析构。
	// 档案的默认值都偏保守——宁可晚报，不要误报
	HealthProfileRegistry healthProfiles;
	{
		HealthProfile model;
		model.id = model_health::kSourceId;
		model.displayName = "模型";
		// 密钥失效、余额不足这类需要人处理的问题，往往让同一端点接着连接失败：
		// 一件事只报一次
		model.suppressTransientWhileAttention = true;
		healthProfiles.registerProfile(model);

		// 配置引用是稀疏事件：一次 Error 就该说，修好就该报恢复，不用等连续几次
		HealthProfile config;
		config.id = ConfigReferenceHealth::kSourceId;
		config.displayName = "配置";
		config.attentionMinFailures = 1;
		config.attentionMinRatio = 0.0;
		config.recoverySuccesses = 1;
		config.recoveryQuietSeconds = 0; // 修好就报恢复，不必再等安静期
		config.minOutageToReportSeconds = 0;
		// 对象名是固定的配置键，不会因为改配置变成孤儿；坏着的键每次检查都会上报，
		// 检查暂停（例如注册表为空）时也不该说“不再使用”
		config.staleSubjectSeconds = 0;
		healthProfiles.registerProfile(config);

		// 消息发送：失败可能是同一条消息重发就能好，用 Transient 的默认档（数量、比例、持续时长）
		HealthProfile outbound;
		outbound.id = ReceiptHealthSink::kSourceId;
		outbound.displayName = "消息发送";
		// 对象名固定不变；协议端断开时回执是 unknown、不上报，闲置不代表“不再使用”
		outbound.staleSubjectSeconds = 0;
		healthProfiles.registerProfile(outbound);
	}
	HealthAggregator healthAggregator(healthProfiles);
	// 模型用量按日期、模型、用途标签累加进会话库的 model_usage 表。声明在 Dock 之前：Dock 持它的指针，先于它析构
	ModelUsageStore modelUsageStore(dbPath);
	// 两个模型适配器每次请求开头从活值取代理（network.proxy 改了下一次请求即用新代理）
	Dock dock(liveSettings.dock, &running);
	// 每次模型调用结束上报一次（成功的调用也算，恢复要靠它）
	dock.setHealthReporter(&healthAggregator);
	dock.setUsageReporter(&modelUsageStore);
	// 后台任务按顺序换模型（ADR-037）：回想与长期记忆提取共用这一个顺序——memory.model →
	// chat.default_model → models.worker，按注册表解析、去重；每次调用前按当前配置现取
	const EndpointChainProvider backgroundModels = [&liveSettings, &models]()
	{
		return resolveEndpointChain({ModelEndpointOptions{liveSettings.memory.get()->model},
									 ModelEndpointOptions{liveSettings.chat.get()->defaultModel},
									 *liveSettings.workerModel.get()},
									models);
	};
	{
		std::string order;
		for (const LabeledEndpoint &target : backgroundModels())
			order += (order.empty() ? "" : " → ") + target.modelLabel;
		if (order.empty())
			LOG_WARNING("回想与长期记忆提取没有可换的模型：memory.model、chat.default_model、models.worker 都没解析出来");
		else
			LOG_INFO("回想与长期记忆提取按这个顺序换模型：" + order);
	}
	// 学习积压（ADR-037）：回想与长期记忆提取换过的模型都没成时，把这次的请求原样存进会话库的
	// learning_backlog，10 分钟后重发、至多 3 次，用完等模型恢复后补，存满 7 天丢弃。两个服务共用这一张表
	LearningBacklog learningBacklog(dbPath);
	// 记忆参数与开关都持活值：记忆库可用时后台线程常驻，memory.enabled 只决定收不收新的轮次、
	// 召回查不查长期记忆（ADR-023 稳定外壳）
	// 会话拆分的总开关（临时，见 Message/ConversationSplit.h）只在这里读一次
	const bool splitConversations = kConversationSplitEnabled;
	MemoryService memoryService(dbPath, conversationStore, dock, models, liveSettings.memory, backgroundModels,
	                            &learningBacklog, conversationIdOf, {},
	                            splitConversations ? splitMemoryHandling(onebot::conversationKindOf) : MemoryHandling{});
	userSession.setMemoryService(&memoryService);
	// 人物卡（ADR-032）：卡片存在长期记忆的事实表里（谓词前缀 card.），这里只是带缓存的读写与渲染。
	// 长期记忆不可用或 memory.enabled 为假时什么都不加、写卡片工具不出现。先于注册表构造、后于它析构
	PersonCards personCards(
		PersonCardBackend{
			[&memoryService] { return memoryService.isEnabled(); },
			[&memoryService](std::uint64_t userId) { return memoryService.cardSlots(userId); },
			[&memoryService](std::uint64_t userId, const std::string &predicate, const std::string &value,
							 const std::string &canonical, std::int64_t sourceId, const std::string &origin,
							 bool hasSourceRows)
			{ return memoryService.setCardSlot(userId, predicate, value, canonical, sourceId, origin, hasSourceRows); },
			[&memoryService] { return memoryService.cardGeneration(); }},
		liveSettings.bot);
	UpdatePersonCardAction updatePersonCardAction(personCards, splitConversations);
	// 群卡（ADR-036）：关于一个群的事实，与人物卡同一套存储（长期记忆的事实表，属主 0、主体 group:<群号>）。
	// 长期记忆不可用或 memory.enabled 为假时什么都不加、写群卡工具不出现。先于注册表构造、后于它析构
	GroupCards groupCards(GroupCardBackend{
		[&memoryService] { return memoryService.isEnabled(); },
		[&memoryService](const std::string &subjectKey, const std::string &prefix)
		{ return memoryService.subjectSlots(kGroupCardOwner, subjectKey, prefix); },
		[&memoryService](const SubjectSlotWrite &write)
		{ return memoryService.setSubjectSlot(kGroupCardOwner, write); },
		[&memoryService](const std::string &subjectKey)
		{ return memoryService.clearSubject(kGroupCardOwner, subjectKey); },
		[&memoryService] { return memoryService.cardGeneration(); },
		[&memoryService](const std::string &prefix)
		{ return memoryService.predicatesInUse(kGroupCardOwner, "group:", prefix); }});
	userSession.setImageAssetStore(&imageAssetStore);
	if (settings.bot.managerId != 0)
		userSession.ensureUserExists(settings.bot.managerId);
	// 语音合成先于注册表构造、后于它析构：send_voice 工具持它的引用
	Voice voice(liveSettings.voice, &running);
	// 认识账本（经历层 E2，ADR-028）：与决策库同一个文件、独立连接，延迟打开——affect.enabled 为真时，
	// 第一次用到它的地方（账本工具、群聊取用、回想）才打开建表。三个账本工具只在管理员私聊里开放、affect
	// 关着时不出现，记不记由她判断；取用（ADR-029）把认识读进判定器与表达请求，回想（ADR-030）经 apply
	// 写入。先于注册表构造、后于它析构
	affect::KnowledgeLedger knowledgeLedger(dbPath);
	RememberGuidanceAction rememberGuidanceAction(knowledgeLedger, liveSettings.affect);
	ReviewGuidanceAction reviewGuidanceAction(knowledgeLedger, liveSettings.affect);
	ForgetGuidanceAction forgetGuidanceAction(knowledgeLedger, liveSettings.affect);
	// 手动回想（经历层 E3，ADR-030）：同样只在管理员私聊里开放；回想服务在下面接线后 bind
	ReflectAction reflectAction(liveSettings.affect);
	// 手动整理（经历层 S5，ADR-041）：同一开放规则，同样在回想服务接线后 bind
	ConsolidateAction consolidateAction(liveSettings.affect);
	ToolRegistry tools;
	ComputerStatus adminComputerStatus(&running);
	GetCurrentModelAction getCurrentModelAction([&userSession](uint64_t userId)
		{ return userSession.getModelName(userId); });
	// 语音总开关是活值 liveSettings.globalVoice（决定 10）：启动时取 voice.enabled；
	// AdminControlAction（#激活语音/#冻结语音）与配置重载（voice.enabled 变化时）都会改它，
	// 后写者生效。send_voice 只读（2026-11-16 起没有每人语音模式，用不用语音由她决定）
	AdminControlAction adminControlAction(adminComputerStatus,
		liveSettings.globalVoice, [&configReloader, &models]()
		{
			const ConfigReloadReport report = configReloader.reload();
			logConfigDiagnostics(report.result.diagnostics);
			// 配置文件热重载：引用的模型名同样对照当前注册表，只记日志、不阻止重载
			if (report.result.success && report.result.snapshot)
			{
				const std::vector<std::string> registeredModels = models.modelNames();
				if (!registeredModels.empty())
					logConfigDiagnostics(checkModelReferences(
						*report.result.snapshot->schema, registeredModels));
			}
			for (const ConfigChange &change : report.result.diff.changes())
			{
				LOG_INFO("配置变化：" + change.path + " [" +
					configChangeImpactName(change.impact) + "]");
			}
			return summarizeReload(report);
		});
	// 搜索与抓取（ADR-023 稳定外壳）：对象始终构造、工具始终注册，是否对模型开放看各自活值里的
	// enabled（Tool::available）；web_search.enabled、web_fetch.enabled 改了下一次请求即生效。
	// 搜索实现目前只有 Tavily（web_search.provider 只能重启；不是 tavily 时加载阶段已把 enabled
	// 置为假）。其余参数与代理改了下一次调用即用新值
	TavilySearchProvider webSearchProvider(liveSettings.webSearch, &running);
	WebSearchAction webSearchAction(webSearchProvider, liveSettings.webSearch);
	tools.registerTool(std::make_unique<ActionTool>(webSearchAction));
	LOG_INFO(std::string("联网搜索工具") + (settings.webSearch.enabled ? "已启用" : "未启用") +
	         "，Provider：" + settings.webSearch.provider);
	// 超长正文走默认小模型做"按问题摘录"，失败时 Action 自动降级为截断；
	// 默认模型每次摘录时从活值现取（ADR-023），重载后下一次摘录即用新值
	WebFetchAction webFetchAction(
		liveSettings.webFetch, &running, WebFetchAction::HttpGet{},
		[&dock, &models, &liveSettings](const std::string &prompt, const std::string &conversationId)
		{
			const std::string distillModel = liveSettings.chat.get()->defaultModel;
			const std::optional<ChatModel> modelPtr = models.find(distillModel);
			if (!modelPtr)
				return std::string{};
			ChatRequest request;
			request.usage_label = "网页摘录";
			request.conversation_id = conversationId;
			request.system_prompt = "你是网页内容提取器，只输出与问题相关的原文摘录。";
			request.history.push_back({"user", prompt});
			const ChatResponse response =
				dock.RequestChat(*modelPtr, distillModel, request);
			if (response.cancelled || response.code != 200)
				return std::string{};
			return response.content;
		});
	tools.registerTool(std::make_unique<ActionTool>(webFetchAction));
	LOG_INFO(std::string("网页抓取工具") + (settings.webFetch.enabled ? "已启用" : "未启用"));
	// 专用模型端点（ModelEndpointResolver）：每次调用时先从活值取 models.vision/drawing/
	// worker 的配置（重载后下一次调用即用新值），再按注册表解析——只填注册名即可，
	// 注册表热重载即时生效；全配形态原样直连。
	// 生图/看图工具、#生成图片、瞥视与话题会话杂务共用这三个来源
	const EndpointProvider visionEndpoint = registryEndpoint(liveSettings.visionModel, models);
	const EndpointProvider drawingEndpoint = registryEndpoint(liveSettings.drawingModel, models);
	const EndpointProvider workerEndpoint = registryEndpoint(liveSettings.workerModel, models);
	tools.registerTool(std::make_unique<GetTimeTool>());
	tools.registerTool(std::make_unique<ActionTool>(getCurrentModelAction));
	tools.registerTool(std::make_unique<RecallConversationTool>(memoryService));
	tools.registerTool(std::make_unique<GenerateImageTool>(dock, imageAssetStore, drawingEndpoint,
														   &groupImageAssets));
	tools.registerTool(std::make_unique<InspectImageTool>(dock, imageAssetStore, visionEndpoint,
														  &groupImageAssets));
	tools.registerTool(std::make_unique<SendImageTool>(imageAssetStore, &groupImageAssets));
	// 用语音说（2026-11-16）：总开关开着且语音服务可用时才开放；对话路径是工具，
	// 话题会话轮是定案动词（下方 setTools 名单），两边都由它合成与送达
	tools.registerTool(std::make_unique<SendVoiceTool>(
		liveSettings.globalVoice, [&voice](const std::string &text) { return voice.toAudio(text); },
		[&voice]() { return voice.reachable(); }));
	tools.registerTool(std::make_unique<ActionTool>(adminControlAction));
	// 离场（ADR-024）：群里被 @ 时她也能结束跟进、被请走时暂时退开。注册表持有，
	// 跟进服务构造后在下方 bind；未接线时不可用（工具表不出现），只在群聊开放
	auto leaveTopicToolOwner = std::make_unique<LeaveTopicTool>();
	LeaveTopicTool &leaveTopicTool = *leaveTopicToolOwner;
	tools.registerTool(std::move(leaveTopicToolOwner));
	// 写群卡（ADR-036）：只在群聊开放；群卡关着（长期记忆不可用）时不可用，工具表不出现
	auto updateGroupCardToolOwner = std::make_unique<UpdateGroupCardTool>();
	updateGroupCardToolOwner->bind(
		[&groupCards](std::uint64_t groupId, const std::string &attribute, const std::string &value)
		{
			const GroupCards::WriteResult result = groupCards.write(groupId, attribute, value);
			return UpdateGroupCardTool::Outcome{result.ok,
												result.ok ? GroupCards::render(result.card) : result.error};
		},
		[&groupCards] { return groupCards.enabled(); });
	tools.registerTool(std::move(updateGroupCardToolOwner));
	SetReminderAction setReminderAction(reminderService);
	ListRemindersAction listRemindersAction(reminderService);
	CancelReminderAction cancelReminderAction(reminderService);
	tools.registerTool(std::make_unique<ActionTool>(setReminderAction));
	tools.registerTool(std::make_unique<ActionTool>(listRemindersAction));
	tools.registerTool(std::make_unique<ActionTool>(cancelReminderAction));
	tools.registerTool(std::make_unique<ActionTool>(rememberGuidanceAction));
	tools.registerTool(std::make_unique<ActionTool>(reviewGuidanceAction));
	tools.registerTool(std::make_unique<ActionTool>(forgetGuidanceAction));
	tools.registerTool(std::make_unique<ActionTool>(reflectAction));
	tools.registerTool(std::make_unique<ActionTool>(consolidateAction));
	tools.registerTool(std::make_unique<ActionTool>(updatePersonCardAction));
	// 看卡片上没自动摆出来的内容（ADR-050）：拆分关着时全都摆着，用不着它
	if (splitConversations)
		tools.registerTool(std::make_unique<ReadPersonCardTool>(personCards));
	std::string registeredTools;
	for (const std::string &toolName : tools.registeredNames())
	{
		if (!registeredTools.empty())
			registeredTools += ", ";
		registeredTools += toolName;
	}
	LOG_INFO("已注册模型工具（含当前未启用的）：" + registeredTools);
	ChatService chatService(dock, userSession, models, tools, memoryService, liveSettings.chat,
							settings.bot.managerId);
	// 杂务模型调用 seam：话题会话（压缩/情绪基调）与 judge 共用一份。模型按名字经注册表在
	// 每次调用时解析（热重载即时生效）；显式配置了 endpoint 的旧形态仍直连；名字未注册时
	// 保持空端点，由 buildOnceWith 回退默认对话模型
	// timeoutMs：0 = 适配器默认 300 秒（话题会话保持不变）；judge 传自己的短超时
	// usageLabel：用量统计里的用途标签
	const auto makeWorkerSeam = [&chatService](EndpointProvider provider, const std::string &usageLabel,
											   long timeoutMs = 0)
	{
		return [&chatService, provider = std::move(provider), usageLabel, timeoutMs](
				   const std::string &systemPrompt, const std::string &userPrompt,
				   const std::string &conversationId)
		{
			return chatService.buildOnceWith(provider(), systemPrompt, userPrompt, timeoutMs, usageLabel,
											 conversationId);
		};
	};
	// 事实卡（经历层 E0，ADR-026）：部署者写的 source/facts.md（可选，与 soul.md 同目录），每次用时现读，
	// 改了下一次请求即生效。affect.enabled 为真时进判定器与两条群聊路径（部署者事实进 system，
	// 现场事实进本轮 user 侧）；关着时请求与此前逐字相同。声明在所有使用者（judge、话题会话、
	// Message）之前、在它们之后析构
	affect::DeployerFacts deployerFacts("source/facts.md");
	// 她的人格（经历层 E1，ADR-027）：判定器读与默认人格同一个 source/soul.md，每次决策现读；
	// 读取上限 16 KiB（资源护栏）。用户经 #设置人格 的个人人格不进判定器。同样声明在 judge 之前
	affect::DeployerFacts deployerSoul("source/soul.md", 16384);
	// R1 决策层（ADR-023 稳定外壳）：基线与 judge 两个策略始终构造，外壳 decisionPolicy 按当前
	// 配置转给其中一个——affect.enabled 为真且 affect.policy 为 judge 时用 judge，否则基线。
	// 两条群回应路径（Message 的 @ 回复、话题会话轮）共用这一个外壳，每次决策按快照选一次；
	// enforce=false 时只记录计划。judge 的每群小时预算在 JudgePolicy 里，跨切换保留
	affect::BaselinePolicy baselinePolicy;
	// judge 要便宜：judge_model 空或不在注册表时一律走 worker 端点（不回退主模型）。
	// 调用目标每次决策时按当前配置解析一次（affect.judge_model、models.worker、注册表都现取），
	// 调用的端点与记录的模型标签出自同一份解析，二者成对一致
	affect::JudgePolicy judgePolicy(
		[&liveSettings, &models, &chatService](std::uint64_t groupId) -> affect::JudgePolicy::Target
		{
			// 注册了的 judge_model；否则 worker 端点；worker 也没配时 buildOnceWith 回退默认对话模型
			const LabeledEndpoint target = resolveLabeledEndpoint(
				liveSettings.affect.get()->judgeModel, *liveSettings.workerModel.get(),
				liveSettings.chat.get()->defaultModel, models);
			return {[&chatService, endpoint = target.endpoint,
					 conversationId = conversationIdOf(ConversationKind::Multi, groupId)](
						const std::string &systemPrompt, const std::string &userPrompt)
					{
						return chatService.buildOnceWith(endpoint, systemPrompt, userPrompt,
														 affect::JudgePolicy::kTimeoutMs, "判定器",
														 conversationId);
					},
					target.modelLabel};
		});
	// 启动时 judge_model 未注册的提示已并入上面的“配置引用注册表”检查：
	// 硬引用 LOG_ERROR、软引用 LOG_WARNING，同一件事不报两遍
	judgePolicy.setFactsSource([&deployerFacts]() { return deployerFacts.read(); });
	judgePolicy.setSoulSource([&deployerSoul]() { return deployerSoul.read(); });
	affect::SwitchingPolicy decisionPolicy(liveSettings.affect, baselinePolicy, judgePolicy);
	InboundMessageQueue inboundQueue;
	OutboundMessageQueue outboundQueue;
	QueuedMessageSender messageSender(outboundQueue);
	// 主动消息出口（ADR-043）：所有“主动找收件人（部署语义上是管理员）”的消息都投到这里。
	// 声明在发送通道之后、回执扇出之前——出口要发消息（sender 先于它构造），
	// 扇出挂它的回执指针（扇出先于它析构）。
	// 三个来源在这里注册，来源 id 由各自的边缘导出（见下）：
	//   health          自检结果，可合并、计入每小时上限；去重交给汇总器自己的冷却（cooldown 0）
	//   friend_request  好友申请，同一 flag 一小时只报一次
	//   daily_greeting  每日早安，用她的口吻渲染，失败就跳过（兜底为空）；不计入上限
	// 来源 id 都由各自的边缘导出（FriendRequestNotifier、daily_greeting、health_alert_pump）
	OutreachSourceRegistry outreachSources;
	// 自检提醒的正文已截断、抹过疑似密钥，可以写进日志供事后核对（logText）；
	// 好友申请含对方填写的文字、早安是给管理员的私话，正文不落盘
	outreachSources.registerSource({health_alert_pump::kOutreachSourceId, OutreachVoice::System, 0,
									true, true, true});
	outreachSources.registerSource({FriendRequestNotifier::kOutreachSourceId,
									OutreachVoice::System, 3600, false, false});
	outreachSources.registerSource({daily_greeting::kOutreachSourceId, OutreachVoice::Persona, 3600,
									false, false});
	OutreachOutbox outbox(
		outreachSources, messageSender,
		// 收件人：把平台的“管理员 ID”翻译成端口里的平台无关地址，这是组合根的事。
		// 每次 flush 现取一次（决定 9：manager_id 目前仍需重启）；没有管理员时返回 nullopt，
		// 出口据此丢弃整批。换成别的平台只需改这个翻译，出口一行不用动
		[&liveSettings]() -> std::optional<OutboundTarget>
		{
			const std::uint64_t managerId = liveSettings.bot.get()->managerId;
			if (managerId == 0)
				return std::nullopt;
			return DirectMessageTarget{std::to_string(managerId)};
		},
		// Persona 渲染：出口不认识 ChatService，只认这个函数。没配管理员时不调模型
		[&chatService, &liveSettings](const OutreachRenderRequest &request)
		{
			const std::uint64_t managerId = liveSettings.bot.get()->managerId;
			if (managerId == 0)
				return std::string();
			// 现在用她口吻渲染的来源只有每日早安；以后多了，按 request.sourceId 分开标
			return chatService.replyInCharacter(managerId, request.prompt, "早安",
												conversationIdOf(ConversationKind::Direct, managerId));
		});
	// 配置引用的周期自检（ADR-043）：记住上一轮报过失败的键，修好后报一次 ok
	ConfigReferenceHealth configReferenceHealth(healthAggregator);
	// 出站回执的健康上报：sent 算成功、failed 算临时故障、unknown 不算（拿不到回执不等于失败）
	ReceiptHealthSink receiptHealthSink(healthAggregator);
	// 出站回执（R0.2 / B2）：带 correlation_id 的投递由传输层拿回协议端答复
	// （真实 message_id / 失败 / 未知），扇出给 affect 执行记录与群自消息回填。
	// registry 只在 WS 模式分配 echo；HTTP 模式同步拿响应体，直接回报 fanout
	DeliveryReceiptFanout receiptFanout;
	DeliveryReceiptRegistry deliveryReceipts(&receiptFanout);
	// 决策记录器始终在扇出里：决策库没打开过时它对回执 no-op
	receiptFanout.addSink(&decisionRecorder);
	// 主动消息出口按 correlation_id 回填自己发出的记录（送达状态与真实消息 ID）
	receiptFanout.addSink(&outbox);
	receiptFanout.addSink(&receiptHealthSink);
	// 提醒：送达才删，明确失败的稍后重试
	receiptFanout.addSink(&reminderService);
	OneBotEventDecoder oneBotEventDecoder;
	OneBotMessageEncoder oneBotMessageEncoder;
	// API 通道（T1 echo 关联）：WS 模式共用 WebSocketApiChannel，HTTP 模式用同步 HttpApiChannel
	WebSocketApiChannel webSocketApiChannel;
	std::unique_ptr<HttpApiChannel> httpApiChannel;
	if (transportConfig.mode == TransportMode::Http)
	{
		httpApiChannel = std::make_unique<HttpApiChannel>(
			transportConfig.http.apiBaseUrl, transportConfig.http.apiAuthToken,
			transportConfig.connectTimeoutMs, transportConfig.requestTimeoutMs, &running);
	}
	OneBotApiChannel &activeApiChannel = httpApiChannel != nullptr
											 ? *httpApiChannel
											 : static_cast<OneBotApiChannel &>(webSocketApiChannel);
	// 能力协商（T2）：pollingThread 探测一次实现端身份，T5/T6 按能力位启用
	CapabilityBroker capabilityBroker(activeApiChannel);
	// 私聊"正在输入"（T5）：仅聊天路径，能力位门控
	TypingIndicator typingIndicator(capabilityBroker, activeApiChannel);
	CommandRegistry commandRegistry(settings.bot.managerId);
	commandRegistry.registryCommand(std::make_unique<HelpCommand>());
	commandRegistry.registryCommand(std::make_unique<ModelListCommand>(models));
	commandRegistry.registryCommand(std::make_unique<SearchSongsCommand>(&running));
	commandRegistry.registryCommand(std::make_unique<QueryModelCommand>(getCurrentModelAction));
	commandRegistry.registryCommand(std::make_unique<GeneratePictureCommand>(dock, drawingEndpoint, conversationIdOf));
	commandRegistry.registryCommand(std::make_unique<ResetChatCommand>(userSession));
	commandRegistry.registryCommand(std::make_unique<ResetContextCommand>(userSession));
	commandRegistry.registryCommand(std::make_unique<SetSoulCommand>(userSession));
	commandRegistry.registryCommand(std::make_unique<SwitchModelCommand>(userSession, models));
	commandRegistry.registryCommand(std::make_unique<RemoveContextCommand>(userSession));
	commandRegistry.registryCommand(std::make_unique<AdminCommand>(adminControlAction));
	// 观察通道状态与群列表（唯一真值在数据库，见 GroupListService）：
	// 总开关与监控群集都是运行时状态，面板改动即时生效、无需重启；
	// 状态服务恒构造（群列表选择器在功能关闭时也要可用）
	std::unique_ptr<GroupListService> groupListService =
		std::make_unique<GroupListService>(dbPath, activeApiChannel);
	// 各 Store 仅在功能启用时构造：关闭时不动用户数据库（不改状态、不写表）
	std::unique_ptr<PerceptionStore> perceptionStore;
	std::unique_ptr<GroupContextStore> groupContextStore;
	if (groupListService->featureEnabled())
	{
		perceptionStore = std::make_unique<PerceptionStore>(dbPath);
		groupContextStore = std::make_unique<GroupContextStore>(dbPath);
		LOG_INFO("观察通道已启用，监控群 " +
				 std::to_string(groupListService->monitoredCount()) +
				 " 个（群内容短时缓冲：每群300条/24小时）");
	}
	// 群自消息 message_id 回填（R0.2）：store 为空时 no-op
	SelfMessageReceiptSink selfMessageReceiptSink(groupContextStore.get());
	receiptFanout.addSink(&selfMessageReceiptSink);
	PerceptionChannel perceptionChannel(groupListService.get(), perceptionStore.get());
	GroupContextService groupContextService(groupListService.get(), liveSettings.bot,
											groupContextStore.get(), &messageSender);
	groupContextService.setSummarizer([&chatService](const std::string &systemPrompt,
													 const std::string &userPrompt,
													 std::uint64_t groupId)
		{
			return chatService.buildOnce(systemPrompt, userPrompt, "群聊摘要",
										 conversationIdOf(ConversationKind::Multi, groupId));
		});
	groupContextService.setSharedAssets(&groupImageAssets);
	// 群聊瞥视（R1.1，ADR-020）：群图异步瞥视成一行派生描述写回群缓冲占位符，
	// 零行为变化（只丰富文本、不触发回应）。视觉复用 models.vision。
	// 稳定外壳（ADR-023）：视觉 seam 始终设置，群内容库存在时瞥视线程常驻（观察通道关闭时
	// store 为空，不起线程）；glance.enabled 与视觉是否就绪（按活值与注册表现判，注册表形态
	// 只填名字也算）都在每张图入队时判断，改了下一张图即生效。seam 每次调用按活值解析端点；
	// 每群每分钟预算每张图取一次
	GlanceService glanceService(groupContextStore.get(), &groupImageAssets, liveSettings.glance);
	glanceService.setVisionReady([visionEndpoint]()
		{ return modelEndpointReadinessText(visionEndpoint(), "视觉", "models.vision").empty(); });
	glanceService.setVision(
		[&dock, &groupImageAssets, visionEndpoint](
			const ImageAsset &asset, const std::string &hint) -> std::string
		{
			const std::string base64 = groupImageAssets.readBase64(asset);
			if (base64.empty())
				return {};
			const VisionResponse response = dock.RequestVision(
				visionEndpoint(), GlanceService::visionPrompt(hint), base64, "群图瞥视",
				conversationIdOf(ConversationKind::Multi, asset.user_id)); // 群资产库里 user_id 是群号
			if (response.cancelled)
				return {};
			if (response.code != 200)
			{
				// 失败原因进日志（生产只留 WARNING+），否则排障只能看到"无结果"
				LOG_WARNING("群聊瞥视视觉调用失败：HTTP " + std::to_string(response.code) +
							(response.error_message.empty() ? "" : "，" + HealthAggregator::sanitizeDetail(response.error_message)) +
							"（" + asset.asset_id + "）");
				return {};
			}
			if (response.content.empty() && !response.refusal.empty())
				LOG_WARNING("群聊瞥视视觉拒绝：说明 " + log_text::charCount(response.refusal) + "（" + asset.asset_id + "）");
			return response.content;
		});
	groupContextService.setGlance(&glanceService);
	// 话题会话（意志层 v2）：每群至多一个存活会话，激活→轮次→保留 2h；
	// 模型经 seam 接入（主模型=人格会话轮，杂务模型=压缩/情绪基调），未配管理员
	// 则无主模型、跟进自动停摆（与主动发言同一底线）
	// affect 持活值，每个会话轮取一次快照；决策记录器与策略外壳都读同一组活值
	EngagementService engagementService(liveSettings.bot, groupContextStore.get(), liveSettings.affect,
										&messageSender);
	engagementService.setDecisionRecorder(&decisionRecorder);
	engagementService.setPolicy(&decisionPolicy);
	engagementService.setDeployerFacts(&deployerFacts);
	// 取用（经历层，ADR-029）：与账本工具共用同一个账本；affect.enabled 为真时群聊两条路径与 judge 读它
	engagementService.setKnowledgeLedger(&knowledgeLedger);
	engagementService.setPersonCards(&personCards);
	if (splitConversations)
		engagementService.setCardNotesOf([](std::uint64_t groupId)
			{ return cardNotesForOthers(onebot::conversationKindOf,
									  conversationIdOf(ConversationKind::Multi, groupId)); });
	engagementService.setGroupCards(&groupCards);
	groupContextService.setEngagement(&engagementService);
	// @ 回复路径的 leave_topic 与会话轮的离场动词落到同一处（ADR-024）
	leaveTopicTool.bind([&engagementService](std::uint64_t groupId, bool stepBack,
											 const std::string &reason)
						{ engagementService.leaveTopic(groupId, stepBack, reason); });
	if (settings.bot.managerId != 0)
	{
		// 用途标签：看过工具结果之后的各轮单独一类，它们的前缀刚发过一遍，缓存命中的情况不同
		const auto engagementUsageLabel = [](const std::vector<ChatMessage> &history)
		{
			const bool afterToolResult = !history.empty() && history.back().role == "tool";
			return afterToolResult ? followUpUsageLabel(kTopicSessionUsageLabel)
								   : std::string(kTopicSessionUsageLabel);
		};
		engagementService.setMainAgent(
			[&chatService, engagementUsageLabel, managerId = settings.bot.managerId](
				const std::string &systemNote, const std::vector<ChatMessage> &history,
				const std::vector<std::string> &toolSchemas, const std::string &conversationId)
			{
				return chatService.requestInCharacter(managerId, systemNote, history, toolSchemas,
													  true, engagementUsageLabel(history), conversationId);
			});
		// 计划 v2 生效的会话轮（经历层 E1）：同一人格，不追加服务契约
		engagementService.setPlannedAgent(
			[&chatService, engagementUsageLabel, managerId = settings.bot.managerId](
				const std::string &systemNote, const std::vector<ChatMessage> &history,
				const std::vector<std::string> &toolSchemas, const std::string &conversationId)
			{
				return chatService.requestInCharacter(managerId, systemNote, history, toolSchemas,
													  false, engagementUsageLabel(history), conversationId);
			});
	}
	engagementService.setConversationIdOf(conversationIdOf);
	engagementService.setWorker(makeWorkerSeam(workerEndpoint, "话题会话杂务"));
	// 私聊滚动摘要（2026-11-08）：锚点前移时把移出窗口的原文合并进摘要。
	// 20 秒短超时（理由同 judge：在回复路径上，别拖住用户），失败即退化为丢弃那段
	chatService.setContextDigestWorker(makeWorkerSeam(workerEndpoint, "对话摘要", 20000));
	// 会话轮可用的注册表工具：群友发图时她能经 inspect_image 看图本身，
	// 而不止占位符里的瞥视一句话（2026-10-30 真机缺陷）；点名让她画图/重发图时
	// generate_image/send_image 的图当场发到群里（生图存群库）。看不懂的人名/梗/事件
	// 可经 klein_web_search/klein_web_fetch 查（2026-10-31：先看懂再开口）；联网工具始终注册，
	// 关着时那一轮不开放（Tool::available）。管理员工具由 setTools 过滤
	engagementService.setTools(&tools, {KleinInspectImageToolName, KleinGenerateImageToolName, KleinSendImageToolName,
		KleinWebSearchToolName, KleinWebFetchToolName, KleinSendVoiceToolName,
		KleinUpdatePersonCardToolName, KleinUpdateGroupCardToolName});
	// 工具出站图入群缓冲：占位符与 @ 路径（Message::dispatch）一致
	engagementService.setOutboundRecorder(
		[&groupContextService](std::uint64_t groupId, const OutboundMessage &message,
							   const std::string &correlationId)
		{ groupContextService.recordOutbound(groupId, message, correlationId); });
	// 冷启动阈值的人数地板/先验：从群列表镜像查成员数
	engagementService.setMemberProvider([&groupListService](std::uint64_t groupId) -> long
		{
			for (const GroupListEntry &entry : groupListService->snapshot())
				if (entry.groupId == groupId)
					return entry.memberCount;
			return 0;
		});
	// 回想（经历层 E3，ADR-030）：她事后把最近的经历想一遍，读法记成反馈、认识的增改进账本。
	// 模型按后台任务的换模型顺序（ADR-037，与长期记忆提取同一个）：首选没成或超时就改用下一个，
	// 每个模型各等 120 秒；每次回想开头按当前配置解析一次。人格与事实与判定器同一来源。
	// 构造在决策库、记录器、账本、群内容库之后，先于它们析构；线程在 pollingThread 之前起、
	// resourceCleanup 里先于 pollingThread 收
	affect::ReflectionService reflectionService(
		decisionStore, decisionRecorder, knowledgeLedger, groupContextStore.get(), liveSettings.affect,
		liveSettings.bot,
		[&liveSettings, &chatService, &backgroundModels](std::uint64_t groupId) -> affect::ReflectionService::Target
		{
			EndpointChain chain = backgroundModels();
			std::string primary = chain.empty() ? liveSettings.chat.get()->defaultModel : chain.front().modelLabel;
			return {[&chatService, chain = std::move(chain),
					 conversationId = conversationIdOf(ConversationKind::Multi, groupId)](
						const std::string &systemPrompt, const std::string &userPrompt, const std::string &purpose)
					{
						const ChatService::OnceAnswer answer = chatService.buildOnceInOrder(
							chain, purpose, systemPrompt, userPrompt, affect::ReflectionRules::kTimeoutMs,
							conversationId);
						return affect::ReflectionService::Answer{answer.text, answer.modelLabel};
					},
					std::move(primary)};
		});
	reflectionService.setSoulSource([&deployerSoul]() { return deployerSoul.read(); });
	reflectionService.setFactsSource([&deployerFacts]() { return deployerFacts.read(); });
	reflectionService.setGroupCards(&groupCards);
	reflectionService.setBacklog(&learningBacklog);
	reflectAction.bind(&reflectionService);
	consolidateAction.bind(&reflectionService);
	forgetGuidanceAction.setGroupEraser([&reflectionService](std::uint64_t groupId)
		{ return reflectionService.forgetGroup(groupId); });
	// 群聊开关、语音总开关、affect.enforce 都持活值（ADR-023）；MessageOptions 里的 bot
	// 身份保持运行值（决定 9）
	Message messageClass(userSession, chatService, messageSender, imageAssetStore,
		commandRegistry, liveSettings.message,
		liveSettings.affect, &typingIndicator, &perceptionChannel,
		&groupContextService, &decisionRecorder, &groupImageAssets, &decisionPolicy,
		&deployerFacts, &knowledgeLedger, {}, splitConversations);
	messageClass.setPersonCards(&personCards);
	messageClass.setGroupCards(&groupCards);
	messageClass.setConversationIdOf(conversationIdOf);
	messageClass.setConversationKindOf(onebot::conversationKindOf);
	// notice/request 事件路由（v2.4.1 T4）+ 好友申请通报（T6）：
	// handler 在 worker 内执行（事件按 user_id 占 lane），生命周期由 main 作用域保证
	FriendRequestNotifier friendRequestNotifier(
		activeApiChannel,
		// 通报走主动消息出口：topic 用申请的 flag，来源声明的 1 小时冷却负责去重
		[&outbox](const std::string &topic, const std::string &text)
		{ outbox.post(OutreachNotice{FriendRequestNotifier::kOutreachSourceId, topic, text, {}}); },
		settings.bot.managerId);
	EventRouter eventRouter;
	eventRouter.subscribe("request.friend", friendRequestNotifier);
	KeyedTaskScheduler messageWorkers(
		settings.messageExecution,
		[](std::exception_ptr error)
		{
			try
			{
				if (error)
					std::rethrow_exception(error);
			}
			catch (const std::exception &exception)
			{
				LOG_ERROR("消息处理任务异常：" + log_text::reasonOf(exception));
			}
			catch (...)
			{
				LOG_ERROR("消息处理任务发生未知异常");
			}
		});
	// 话题会话任务提交（意志层 v2）：会话轮进群 lane（高位标志避免与
	// user_id 撞车），同群串行、跨群并行，模型调用不阻塞 worker/polling 线程
	{
		constexpr std::uint64_t kGroupLaneFlag = 0x8000'0000'0000'0000ULL;
		engagementService.setSubmitTurn([&messageWorkers, &engagementService](
											std::uint64_t groupId)
			{ messageWorkers.submit(groupId | kGroupLaneFlag,
				[&engagementService, groupId]()
				{ engagementService.runTurn(groupId); }); });
	}
	LOG_INFO("消息执行器线程：初始 " +
		std::to_string(settings.messageExecution.initialWorkerThreads) +
		"，最大 " + std::to_string(settings.messageExecution.maxWorkerThreads) +
		"，队列容量 " + std::to_string(settings.messageExecution.maxPendingMessages));
	glanceService.start();
	reflectionService.start();
	const AlertsWiring alertsWiring{healthAggregator,       outbox,
									configReferenceHealth, configStore,
									models,               liveSettings.alerts};
	std::thread timingThread(pollingThread, std::ref(chatService), std::ref(messageSender), std::ref(reminderService), std::ref(capabilityBroker), std::ref(perceptionChannel), groupContextStore.get(), groupListService.get(), std::ref(groupContextService), std::ref(engagementService), std::ref(groupImageAssets), std::ref(reflectionService), settings.bot.managerId, std::cref(alertsWiring), std::ref(modelUsageStore), std::cref(running));

	std::thread transportThread;
	switch (transportConfig.mode)
	{
	case TransportMode::ForwardWebSocket:
		transportThread = std::thread(
			MyWebSocket::connectWebSocket,
			std::cref(transportConfig.forwardWebSocket),
			std::ref(inboundQueue), std::ref(outboundQueue),
			std::ref(webSocketApiChannel), std::ref(deliveryReceipts),
			std::cref(oneBotEventDecoder), std::cref(oneBotMessageEncoder),
			std::cref(running));
		break;
	case TransportMode::ReverseWebSocket:
		transportThread = std::thread(
			MyReverseWebSocket::connectReverseWebSocket,
			std::cref(transportConfig.reverseWebSocket),
			std::ref(inboundQueue), std::ref(outboundQueue),
			std::ref(webSocketApiChannel), std::ref(deliveryReceipts),
			std::cref(oneBotEventDecoder), std::cref(oneBotMessageEncoder),
			std::cref(running));
		break;
	case TransportMode::Http:
		transportThread = std::thread(
			OneBotHttpTransport::run,
			std::cref(transportConfig),
			std::ref(inboundQueue), std::ref(outboundQueue),
			std::cref(oneBotEventDecoder), std::cref(oneBotMessageEncoder),
			static_cast<DeliveryReceiptSink *>(&receiptFanout),
			std::cref(running));
		break;
	}

	std::thread panelThread;
	if (settings.webUi.enabled)
	{
		panelThread = std::thread(
			ConfigPanelServer::run,
			settings.webUi, configPath, std::cref(configStore), std::ref(configReloader),
			std::ref(models), groupListService.get(), std::cref(running), &activeApiChannel, &modelUsageStore);
	}

	// 入站连发合并（R2.2，私聊范围）：纯文本私聊连发先攒桶，静默 1.5s / 满 5 条 / 首条后 10s
	// 整桶放行；命令、图片/附件、群聊与事件直通（先放行同用户已攒的桶，保证顺序）。
	// 一个 Burst 提交为该用户 lane 上的一个任务，任务内逐条处理、逐条回复（N 进 N 出），
	// 每条请求尾部带"后面还有哪几条"的事实性注记。只在主线程使用，不新增线程
	InboundCoalescer inboundCoalescer;
	const auto submitBurst = [&](Burst burst)
	{
		auto shared = std::make_shared<Burst>(std::move(burst));
		const TaskSubmitResult submitResult = messageWorkers.submit(
			shared->user_id,
			[&messageClass, &eventRouter, &perceptionChannel, &groupContextService,
			 &liveSettings, shared]() {
			// 长度上限在任务开头从活值取一次（ADR-023），重载后下一批消息即用新值
			const std::size_t maxMessageTokens = liveSettings.chat.get()->maxMessageTokens;
			for (std::size_t index = 0; index < shared->messages.size(); ++index)
				workingThread(messageClass, eventRouter, perceptionChannel, groupContextService,
							  shared->messages[index], maxMessageTokens,
							  burstFollowUpNote(shared->messages, index));
		});
		if (submitResult == TaskSubmitResult::Full)
		{
			LOG_WARNING("消息执行队列已满，拒绝新的入站消息");
			for (const InboundMessage &message : shared->messages)
				if (messageClass.messageFilter(message))
					messageClass.sendError(message, "系统繁忙，请稍后重试。");
		}
	};

	while (running.load())
	{
		if (receivedSignal != 0)
		{
			LOG_INFO("收到退出信号：" + std::to_string(receivedSignal));
			running.store(false);
			break;
		}

		auto msg = inboundQueue.tryPop();
		const std::int64_t nowMs = inboundCoalescer.nowMs();
		if (msg)
		{
			for (Burst &burst : inboundCoalescer.offer(std::move(*msg), nowMs))
				submitBurst(std::move(burst));
		}
		for (Burst &burst : inboundCoalescer.flushDue(nowMs))
			submitBurst(std::move(burst));
		if (!msg)
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}

	// 退出时尚在连发桶里的消息不再提交（执行器即将停止），只记日志
	{
		std::size_t dropped = 0;
		for (const Burst &burst : inboundCoalescer.flushAll())
			dropped += burst.messages.size();
		if (dropped > 0)
			LOG_INFO("退出时丢弃连发桶中尚未处理的私聊消息 " + std::to_string(dropped) + " 条");
	}

	resourceCleanup(running, messageWorkers, glanceService, memoryService, reflectionService,
					timingThread, transportThread, panelThread);
	Log::getInstance().shutdown();

	return 0;
}
