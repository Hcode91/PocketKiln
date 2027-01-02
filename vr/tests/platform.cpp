// g++ -std=c++17 platform.cpp -o platform && ./platform
#include "../meta/platform.cpp"
#include <cassert>

int main() {
    // Startup order from Manta, including its repeated user queries.
    struct Call { uint64_t (*ask)(); uint32_t type; };
    const Call calls[] = {
        {ovr_UnityInitWrapperAsynchronous, INITIALIZE},
        {ovr_Achievements_GetAllDefinitions, 0x03D3458D},
        {ovr_User_GetAccessToken, 0x06A85ABE},
        {ovr_User_GetLoggedInUser, 0x436F345D},
        {ovr_Achievements_GetAllProgress, 0x4F9FDE1D},
        {ovr_User_GetLoggedInUser, 0x436F345D},
        {ovr_User_GetLoggedInUser, 0x436F345D}
    };
    assert(!ovr_PopMessage());
    uint64_t id = 0;
    for (auto call : calls) {
        auto request = call.ask();
        assert(request == ++id);
    }
    id = 0;
    for (auto call : calls) {
        auto *m = ovr_PopMessage();
        assert(m && ovr_Message_GetRequestID(m) == ++id);
        assert(ovr_Message_GetType(m) == call.type);
        assert(ovr_Message_IsError(m) && ovr_Message_GetError(m));
        ovr_FreeMessage(m);
    }
    assert(!ovr_PopMessage());
}
