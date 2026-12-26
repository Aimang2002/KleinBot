#ifndef MESSAGE_OPTIONS_H
#define MESSAGE_OPTIONS_H

#include "../Port/BotIdentity.h"

struct MessageOptions
{
    BotIdentity bot;
    bool groupChatEnabled = true;
};

#endif
