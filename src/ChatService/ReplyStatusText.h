#ifndef REPLY_STATUS_TEXT_H
#define REPLY_STATUS_TEXT_H

#include "ChatService.h"

#include <string>

// 一次回复里程序的状况给用户看的固定句。只由种类决定，不带供应商返回的文字

// 某一种程序出错对应的一句
std::string failureText(ReplyFailure failure);

// 程序出错或模型没给内容时的一句，其余情况为空
std::string failureText(const ChatReply &reply);

// 她的话发完之后另发的一条
std::string noticeText(ReplyNotice notice);

#endif // REPLY_STATUS_TEXT_H
