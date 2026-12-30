#ifndef HOST_RESOLVER_H
#define HOST_RESOLVER_H

#include <boost/asio/ip/tcp.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <string>

// 有时限、听停止信号的域名解析。
// 系统的解析函数一旦开始就没法中断，Asio 的异步解析也一样（析构时会等它做完）。所以放到
// 单独的线程里做，到时限或要停止时不再等它；它自己查完就结束。上一次还没查完时接着等
// 同一次，不会越积越多：一个 HostResolver 至多有一个这样的线程。
class HostResolver
{
public:
    using Addresses = boost::asio::ip::tcp::resolver::results_type;
    using LookUp = std::function<Addresses(const std::string &host, const std::string &port)>;

    static Addresses systemLookUp(const std::string &host, const std::string &port);

    // lookUp 供测试替换
    explicit HostResolver(LookUp lookUp = systemLookUp);

    // 超时抛 timed_out，停止抛 operation_aborted，查不到抛系统给的错误。
    // 同一个对象每次都应当查同一个地址
    Addresses resolve(const std::string &host, const std::string &port,
                      std::chrono::milliseconds timeout, const std::atomic<bool> &running);

private:
    const LookUp lookUp;
    std::future<Addresses> pending;
};

#endif // HOST_RESOLVER_H
