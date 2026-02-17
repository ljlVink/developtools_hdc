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
#include <mutex>
#include <queue>
#include <functional>
using namespace Hdc;

static std::atomic<Hdc::HdcSessionBase*> g_daemonInstance{nullptr};
static std::atomic<bool> g_daemonRunning{false};
static std::thread g_daemonThread;

static struct ShellSession {
    HdcClient *client = nullptr;
    uv_loop_t loop;
    uv_async_t inputAsync;
    uv_async_t stopAsync;
    std::mutex inputMutex;
    std::queue<std::string> inputQueue;
    std::function<void(const std::string&)> dataFunc;
    napi_threadsafe_function tsfn = nullptr;
    std::mutex tsfnMutex;
    std::string tempBuffer;
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<bool> ready{false};
} g_shell;

static void CallJsDataCallback(napi_env env, napi_value js_callback, void *context, void *data) {
    if (env == nullptr || js_callback == nullptr) {
        delete static_cast<std::string*>(data);
        return;
    }
    std::string *str = static_cast<std::string*>(data);
    napi_value argv;
    napi_create_string_utf8(env, str->c_str(), str->length(), &argv);
    napi_value undefined;
    napi_get_undefined(env, &undefined);
    napi_call_function(env, undefined, js_callback, 1, &argv, nullptr);
    delete str;
}

static void OnShellInput(uv_async_t *handle) {
    std::lock_guard<std::mutex> lock(g_shell.inputMutex);
    while (!g_shell.inputQueue.empty()) {
        std::string data = g_shell.inputQueue.front();
        g_shell.inputQueue.pop();
        if (g_shell.client) {
            g_shell.client->SendInput(data);
        }
    }
}

static void OnShellStop(uv_async_t *handle) {
    uv_close(reinterpret_cast<uv_handle_t*>(&g_shell.inputAsync), nullptr);
    uv_close(reinterpret_cast<uv_handle_t*>(&g_shell.stopAsync), nullptr);
}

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

static napi_value StartShell(napi_env env, napi_callback_info info) {
    napi_value result;
    if (g_shell.running.load()) {
        napi_get_boolean(env, true, &result);
        return result;
    }

    g_shell.dataFunc = [](const std::string &data) {
        std::lock_guard<std::mutex> lock(g_shell.tsfnMutex);
        if (g_shell.tsfn != nullptr) {
            std::string *copy = new std::string(data);
            napi_call_threadsafe_function(g_shell.tsfn, copy, napi_tsfn_nonblocking);
        } else {
            g_shell.tempBuffer.append(data);
        }
    };

    g_shell.running.store(true);
    g_shell.ready.store(false);

    g_shell.thread = std::thread([]() {
        try {
            int port = DEFAULT_PORT;
            string serverListenString = DEFAULT_SERVER_ADDR_IP;
            serverListenString += ":";
            serverListenString += std::to_string(port);

            uv_loop_init(&g_shell.loop);

            HdcClient client(false, serverListenString, &g_shell.loop);
            client.Initial("");
            client.dataCallback = &g_shell.dataFunc;
            g_shell.client = &client;

            // Init async handles on the shell loop for cross-thread communication
            uv_async_init(&g_shell.loop, &g_shell.inputAsync, OnShellInput);
            uv_async_init(&g_shell.loop, &g_shell.stopAsync, OnShellStop);

            g_shell.ready.store(true);

            client.ExecuteCommand("shell"); // blocks until loop exits

            g_shell.client = nullptr;
            g_shell.ready.store(false);
            g_shell.running.store(false);
        } catch (...) {
            g_shell.client = nullptr;
            g_shell.ready.store(false);
            g_shell.running.store(false);
        }
    });

    g_shell.thread.detach();

    // Wait for shell session to be ready (up to 3 seconds)
    for (int i = 0; i < 30 && !g_shell.ready.load(); i++) {
        uv_sleep(100);
    }

    napi_get_boolean(env, g_shell.ready.load(), &result);
    return result;
}

static napi_value StopShell(napi_env env, napi_callback_info info) {
    napi_value result;
    if (!g_shell.running.load()) {
        napi_get_boolean(env, true, &result);
        return result;
    }

    uv_async_send(&g_shell.stopAsync);

    {
        std::lock_guard<std::mutex> lock(g_shell.tsfnMutex);
        if (g_shell.tsfn != nullptr) {
            napi_release_threadsafe_function(g_shell.tsfn, napi_tsfn_abort);
            g_shell.tsfn = nullptr;
        }
    }

    g_shell.tempBuffer.clear();

    napi_get_boolean(env, true, &result);
    return result;
}

static napi_value OnData(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    if (argc < 1) {
        napi_throw_error(env, nullptr, "Missing callback argument");
        return nullptr;
    }

    napi_threadsafe_function tsfn;
    napi_value resourceName;
    napi_create_string_utf8(env, "shell_data_callback", NAPI_AUTO_LENGTH, &resourceName);
    napi_status status = napi_create_threadsafe_function(
        env, args[0], nullptr, resourceName,
        0,    // max queue size (0 = unlimited)
        1,    // initial thread count
        nullptr, nullptr, nullptr,
        CallJsDataCallback,
        &tsfn);

    if (status != napi_ok) {
        napi_throw_error(env, nullptr, "Failed to create threadsafe function");
        return nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(g_shell.tsfnMutex);
        // Release previous callback if any
        if (g_shell.tsfn != nullptr) {
            napi_release_threadsafe_function(g_shell.tsfn, napi_tsfn_release);
        }
        g_shell.tsfn = tsfn;

        // Flush any buffered data to the new callback
        if (!g_shell.tempBuffer.empty()) {
            std::string *copy = new std::string(g_shell.tempBuffer);
            napi_call_threadsafe_function(g_shell.tsfn, copy, napi_tsfn_nonblocking);
            g_shell.tempBuffer.clear();
        }
    }

    return nullptr;
}

static napi_value SendInput(napi_env env, napi_callback_info info) {
    if (!g_shell.running.load() || !g_shell.ready.load()) {
        napi_throw_error(env, nullptr, "Shell session is not running");
        return nullptr;
    }

    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

    if (argc < 1) {
        napi_throw_error(env, nullptr, "Missing data argument");
        return nullptr;
    }

    // Get the UTF-8 string data
    size_t str_len;
    napi_get_value_string_utf8(env, args[0], nullptr, 0, &str_len);
    char* buf = new char[str_len + 1];
    napi_get_value_string_utf8(env, args[0], buf, str_len + 1, &str_len);
    std::string data(buf, str_len);
    delete[] buf;

    // Queue the data and wake the shell loop to send it
    {
        std::lock_guard<std::mutex> lock(g_shell.inputMutex);
        g_shell.inputQueue.push(std::move(data));
    }
    uv_async_send(&g_shell.inputAsync);

    return nullptr;
}

EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor desc[] = {
        {"executeCommand", nullptr, ExecuteCommand, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"startDaemon", nullptr, StartDaemon, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"startShell", nullptr, StartShell, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"stopShell", nullptr, StopShell, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"onData", nullptr, OnData, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"sendInput", nullptr, SendInput, nullptr, nullptr, nullptr, napi_default, nullptr},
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
