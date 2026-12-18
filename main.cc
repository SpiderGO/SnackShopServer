#include <drogon/drogon.h>
int main() {
    //Set HTTP listener address and port
#ifdef SNACKSHOP_TEST_HTTP_PORT
    drogon::app().setThreadNum(4);
    drogon::app().addListener("127.0.0.1", SNACKSHOP_TEST_HTTP_PORT);
#else
    drogon::app().addListener("0.0.0.0", 5555);
#endif
    //Load config file
    //drogon::app().loadConfigFile("../config.json");
    //drogon::app().loadConfigFile("../config.yaml");
    //Run HTTP framework,the method will block in the internal event loop
    drogon::app().run();
    return 0;
}
