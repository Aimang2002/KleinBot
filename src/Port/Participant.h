#ifndef PARTICIPANT_H
#define PARTICIPANT_H

#include <string>

// 会话里的一个参与者，由平台边缘填。核心不拿编号去和配置里的号码比对：
// “是不是主人”“是不是她自己”由边缘判断好
struct Participant
{
    // 不透明字符串，核心只比较是否相同；同一个人在同一平台的不同会话里相同
    std::string id;
    std::string displayName; // 在这个会话里怎么称呼
    bool isOwner = false;    // 主人（部署者）
    bool isSelf = false;     // 她自己
};

#endif // PARTICIPANT_H
