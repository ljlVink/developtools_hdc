#include "napi/native_api.h"
#include "napi/native_node_api.h"
#include "client.h"
#include "server.h"
#include "common.h"
#include "hilog/log.h"
#include "daemon.h"
#include <unistd.h>
#include <thread>
#include <atomic>
using namespace Hdc;

static std::atomic<Hdc::HdcSessionBase*> g_daemonInstance{nullptr};
static std::atomic<bool> g_daemonRunning{false};
static std::thread g_daemonThread;

static napi_value ExecuteCommand(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2];
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    if (argc < 1) {
        napi_throw_error(env, nullptr, "Missing command argument");
        return nullptr;
    }
    size_t str_len;
    napi_get_value_string_utf8(env, argv[0], nullptr, 0, &str_len);
    char* command_str = new char[str_len + 1];
    napi_get_value_string_utf8(env, argv[0], command_str, str_len + 1, &str_len);
    command_str[str_len] = '\0';
    string command = command_str;
    delete[] command_str;
    int port = DEFAULT_PORT;
    string serverListenString = DEFAULT_SERVER_ADDR_IP;
    serverListenString += ":";
    serverListenString += std::to_string(port);
    uv_loop_t loopMain;
    uv_loop_init(&loopMain);
    HdcClient client(false, serverListenString, &loopMain);
    client.Initial("");
    std::string capturedOutput;
    client.outputCapture = &capturedOutput;
    client.ExecuteCommand(command); //blocking....
    if (capturedOutput.empty()) {
        capturedOutput = "NO output\n";
    }
    napi_value ret;
    napi_create_string_utf8(env, capturedOutput.c_str(), capturedOutput.length(), &ret);
    return ret;
}

static napi_value StartDaemon(napi_env env, napi_callback_info info) {
    if (g_daemonRunning.load()) {
        napi_value ret;
        napi_get_boolean(env, true, &ret);
        return ret;
    }
    
    g_daemonThread = std::thread([]() {
        try {
            g_daemonRunning.store(true);
            int port = DEFAULT_PORT;
            string serverListenString = DEFAULT_SERVER_ADDR_IP;
            serverListenString += ":";
            serverListenString += std::to_string(port);
            HdcServer server(true);
            if (!server.Initial(serverListenString.c_str())) {
                g_daemonRunning.store(false);
                return;
            }
            g_daemonInstance.store(&server);
            server.WorkerPendding();
            g_daemonInstance.store(nullptr);
            g_daemonRunning.store(false);
            
        } catch (const std::exception& e) {
            g_daemonInstance.store(nullptr);
            g_daemonRunning.store(false);
        } catch (...) {
            g_daemonInstance.store(nullptr);
            g_daemonRunning.store(false);
        }
    });
    
    g_daemonThread.detach();
    uv_sleep(START_SERVER_FOR_CLIENT_TIME);
    napi_value ret;
    napi_get_boolean(env, true, &ret);
    return ret;
}

EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor desc[] = {
        {"executeCommand", nullptr, ExecuteCommand, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"startDaemon", nullptr, StartDaemon, nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);
    return exports;
}
EXTERN_C_END

extern "C" __attribute__((constructor)) void RegisterEntryModule(void) { 
    static napi_module hdcModule = {
        .nm_version = 1,
        .nm_flags = 0,
        .nm_filename = nullptr,
        .nm_register_func = Init,
        .nm_modname = "hdc_napi.z",
        .nm_priv = ((void *)0),
        .reserved = {0},
    };
    napi_module_register(&hdcModule); 
}
