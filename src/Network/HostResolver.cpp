#include "HostResolver.h"

#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/system/system_error.hpp>

#include <thread>
#include <utility>

HostResolver::Addresses HostResolver::systemLookUp(const std::string &host, const std::string &port)
{
    boost::asio::io_context ioContext;
    return boost::asio::ip::tcp::resolver(ioContext).resolve(host, port);
}

HostResolver::HostResolver(LookUp lookUp) : lookUp(std::move(lookUp))
{
}

HostResolver::Addresses HostResolver::resolve(
    const std::string &host, const std::string &port,
    std::chrono::milliseconds timeout, const std::atomic<bool> &running)
{
    if (!pending.valid())
    {
        // 线程只用自己的这份拷贝，本对象先析构也没关系
        std::packaged_task<Addresses()> task(
            [lookUp = lookUp, host, port] { return lookUp(host, port); });
        pending = task.get_future();
        std::thread(std::move(task)).detach();
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (pending.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready)
    {
        if (!running.load())
        {
            throw boost::system::system_error(boost::asio::error::operation_aborted);
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            throw boost::system::system_error(boost::asio::error::timed_out);
        }
    }
    return pending.get();
}
