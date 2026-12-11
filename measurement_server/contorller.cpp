#include "controller.hpp"
#include <cstdint>
#include <netinet/in.h>
#include <vector>
#include <memory>
#include <utility>

using namespace std;

/*class Controller{
    public:
    Controller(int sta_expected, int sock_fd);
    bool start_controller();
    private:
    void run_test();
};
*/

//Instaniatin Controller object
Controller::Controller(int sta_expected, int sock_fd)
    : sta_expected(sta_expected), sock_fd(sock_fd) {
    vector<unique_ptr<sta_control>> sta_v (0);
    sta_registered = 0;
}

//Creating a new sta-control object and adding it into the sta_v of Controller
void Controller::register_sta(in_addr node_ip){
    unique_ptr<sta_control> node = make_unique<sta_control>();

    uint16_t n =  this->sta_v.size();

    node->esp_num = n;
    node->sta_ip = node_ip;

    this->sta_v.push_back(move(node));
}

void Controller::set_sta_state(unique_ptr<sta_control>& sta, STA_state state){
    if (!sta_set_status(sta, state)) {
        //!TODO
        //!Debug msg
    }
}

void Controller::run_test(){
    switch (this->state) {
        case Controller_State::INIT:
            if (this->sta_expected > 0){
                this->state = WAITING_FOR_ALL_STA;
            }
            else{
                this->state = TEST_END;
            }
            break;

        case Controller_State::WAITING_FOR_ALL_STA:

            break;
        case Controller_State::WAITING_FOR_SYNC:
            break;
        case Controller_State::CONFIGURING:
            break;
        case Controller_State::ARMED:
            break;
        case Controller_State::TEST_RUNNING:
            break;
        case Controller_State::TEST_FINALIZING:
            break;
        case Controller_State::TEST_END:
            break;
        case Controller_State::TEST_ERROR:
            break;
    }
}
