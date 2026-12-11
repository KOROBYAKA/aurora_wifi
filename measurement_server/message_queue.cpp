#include <optional>
#include <queue>
#include <mutex>
#include <condition_variable>
#include "message_queue.hpp"

using namespace std;

template <typename T>
bool Message_Queue<T>::push(T msg){
    unique_lock<mutex> lk(this->mq_m);
    if (!this->closed){
    this->msg_queue.push(move(msg));
    lk.unlock();
    cv.notify_one();
    return true;}
    else{
        return false;
    }
};

template <typename T>
optional<T> Message_Queue<T>::pop(){
    unique_lock<mutex> u_lk(this->mq_m);
    this->cv.wait(u_lk, [this](){return !msg_queue.empty() || closed;});
    if (this->msg_queue.empty() && this->closed) return {};
    T msg = move(this->msg_queue.front());
    this->msg_queue.pop();
    return msg;
}

template <typename T>
void Message_Queue<T>::close(){
    {   //lock guard scope
        lock_guard<mutex> lk(this->mq_m);
        this->closed = true;
    }
    this->cv.notify_all();
}
