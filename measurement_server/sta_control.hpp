#include <cstdint>
#include <netinet/in.h>
#include <memory>
#include <time.h>

using namespace std;

enum STA_state{
    WAITING_FOR_CONNECTION,
    REGISTRATION,
    PTP_SYNCHRONIZING,
    DONE,
};

struct sta_control{
    STA_state state = WAITING_FOR_CONNECTION;
    uint16_t esp_num;
    in_addr sta_ip;
};

unique_ptr<sta_control> register_sta();

STA_state* sta_status(unique_ptr<sta_control> sta);

bool sta_set_status(unique_ptr<sta_control>& sta, STA_state state);
