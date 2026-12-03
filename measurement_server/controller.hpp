#include "sta_control.hpp"
#include <cstdint>
#include <vector>
#include <netinet/in.h>

using namespace std;

enum Controller_State{
    INIT,
    WAITING_FOR_ALL_STA,
    WAITING_FOR_SYNC,
    CONFIGURING,
    ARMED,
    TEST_RUNNING,
    TEST_FINALIZING,
    TEST_END,
    TEST_ERROR
};


class Controller{
    public:
    Controller(int sta_expected, int sock_fd);
    bool start_controller();
    private:
    void register_sta(in_addr node_ip);
    void set_sta_state(unique_ptr<sta_control>& sta, STA_state state);
    void run_test();


    Controller_State state = INIT;
    vector<unique_ptr<sta_control>> sta_v;
    uint16_t sta_expected;
    uint16_t sta_registered = 0;
    int sock_fd;
};
