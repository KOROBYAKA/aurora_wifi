#ifndef AURORA_MEASUREMENT_MESSAGE_QUEUE_HPP
#define AURORA_MEASUREMENT_MESSAGE_QUEUE_HPP

#include <condition_variable>
#include <mutex>
#include <optional>
#include <queue>
#include <utility>

template <typename T>
class Message_Queue {
public:
    bool push(T msg)
    {
        std::unique_lock<std::mutex> lock(mq_m);
        if (closed) {
            return false;
        }
        msg_queue.push(std::move(msg));
        lock.unlock();
        cv.notify_one();
        return true;
    }

    std::optional<T> pop()
    {
        std::unique_lock<std::mutex> lock(mq_m);
        cv.wait(lock, [this] { return !msg_queue.empty() || closed; });
        if (msg_queue.empty()) {
            return std::nullopt;
        }
        T msg = std::move(msg_queue.front());
        msg_queue.pop();
        return msg;
    }

    void close()
    {
        {
            std::lock_guard<std::mutex> lock(mq_m);
            closed = true;
        }
        cv.notify_all();
    }

private:
    std::queue<T> msg_queue;
    std::mutex mq_m;
    std::condition_variable cv;
    bool closed = false;
};

#endif
