#include "HelpCommand.h"
#include "HelpText.h"
#include "../Version/VersionInfo.h"

CommandResult HelpCommand::execute(const CommandContext &ctx)
{
    return {TextMessage{std::string(kHelpText) +
                        "\n\n当前克莱茵版本:" + VersionInfo::versionString() +
                        " (" + VersionInfo::gitHash() + ")" +
                        "\nCreate:@埃芒"}};
}
