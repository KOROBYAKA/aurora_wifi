#include <optional>
#include <thread>
#include <queue>
#include <mutex>
#include <condition_variable>

using namespace std;

template <typename T>
class Message_Queue{
    public:
        bool push(T);
        optional<T> pop();
        void close();

    private:
        queue<T> msg_queue;
        mutex mq_m;
        condition_variable cv;
        bool closed = false;
};
