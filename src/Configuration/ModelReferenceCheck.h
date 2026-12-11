#ifndef MODEL_REFERENCE_CHECK_H
#define MODEL_REFERENCE_CHECK_H

/*
 * 配置里的模型名引用检查：配置只记模型名，真正的端点、密钥与 API 标准来自
 * ModelsName.json。注册表可以在配置面板里随时增删，两边一旦对不上，运行期才会以
 * “当前模型未注册”、功能不可用或静默回退的形式暴露。本头文件只声明纯函数：
 * 输入当前配置、一组已注册模型名，以及可选的“保存前”参照，输出每个失效引用的诊断，
 * 不读写文件、不碰注册表。
 *
 * 引用分两类：
 *   - 硬引用（Error）：名字不在注册表就直接失败、没有回退——chat.default_model；
 *     models.vision/drawing 的注册表形态（只填 model，没填 endpoint）没有可用端点，
 *     对应功能直接不可用。
 *   - 软引用（Warning）：有设计好的回退——memory.model 回退 chat.default_model →
 *     models.worker；affect.judge_model 回退 models.worker（再回退默认对话模型）；
 *     models.worker.model 回退 chat.default_model。memory.model 与 affect.judge_model
 *     只在真的会用到时检查：前者看 memory.enabled，后者看 affect.enabled + policy=judge。
 *
 * 空字符串（没配置）不算引用。models.vision/drawing/worker 显式填了 endpoint 的
 * 直连旧形态不查注册表。没写 memory.model 时加载阶段会把它填成 chat.default_model，
 * 两边同名时只由 chat.default_model 那条报一次。
 *
 * “保存”类检查用 baseline 区分“本次弄坏”与“原本就失效”：旧故障不该挡住修复动作
 * （先加新模型、再改配置）。面板保存注册表与保存配置各传自己那一半参照；启动与
 * 配置热重载不传，硬引用缺模型一律 Error。
 */
#include "ConfigDiagnostic.h"
#include "SchemaConfig.h"

#include <string>
#include <vector>

// 保存前的参照，两半都可空：
//   config           保存前的配置（保存配置时传当前生效快照）：同一个键的值没变、
//                    新值又不在注册表里，就是“原本就失效”；值变了则是本次改坏的。
//   registeredModels 保存前的注册表名字（保存注册表时传进程内当前副本）：新值保存前
//                    在表里、保存后不在，是本次删掉的；保存前就不在则是原本就失效。
struct ModelReferenceBaseline
{
    const SchemaConfig *config = nullptr;
    const std::vector<std::string> *registeredModels = nullptr;
};

// registeredModels：注册表里全部模型名（registryModelNames / ModelRegistry::modelNames 的结果）
std::vector<ConfigDiagnostic> checkModelReferences(
    const SchemaConfig &config, const std::vector<std::string> &registeredModels,
    const ModelReferenceBaseline &baseline = {});

#endif // MODEL_REFERENCE_CHECK_H
