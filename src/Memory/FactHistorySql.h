#ifndef FACT_HISTORY_SQL_H
#define FACT_HISTORY_SQL_H

// 读写 memory_fact_history 的几个地方共用的 SQL 片段
#include <string>

namespace fact_history
{
// 墓碑（ADR-054）：“忘掉这件事”那句话留下的一行。没有内容，来源就是那句话的来源；比它早的说法写不回来。
// 用的是撤销的状态，召回本来就跳过它，换回旧程序也一样；真正的版本一定有值，不会认混
inline const std::string kTombstone = "(status='retracted' AND value_text='')";

// 一行是什么时候说的：那一批的第一行；第一行没落库就用最后一行；0 = 都没落库，分不清先后
inline std::string saidAtColumn(const std::string &table = {})
{
    const std::string prefix = table.empty() ? table : table + ".";
    return "(CASE WHEN " + prefix + "source_start_id>0 THEN " + prefix + "source_start_id ELSE " + prefix +
           "source_end_id END)";
}
} // namespace fact_history

#endif // FACT_HISTORY_SQL_H
