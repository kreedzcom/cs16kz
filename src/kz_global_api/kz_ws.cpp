#include "amxxmodule.h"

#include "pdata.h"
#include "kz_ws.h"
#include "kz_util.h"
#include "kz_cvars.h"
#include "kz_storage.h"
#include "kz_self_hash.h"
#include "kz_replay.h"
#include <chrono>

std::unordered_map<int, WSMessageFunc> g_callback_map;
kz::websocket g_websocket;
std::atomic<WSState> g_websocket_state;
std::atomic<uint64_t> g_ws_connection_epoch{0};

kz::queue<log_entry> g_ws_log(64);
kz::queue<std::shared_ptr<std::string>> g_outgoing_queue(64);
kz::queue<std::function<void()>> g_incoming_queue(64);

static std::atomic<bool> g_ws_auto_reconnect_allowed{true};

static void kz_ws_forbid_auto_reconnect(void)
{
    g_ws_auto_reconnect_allowed.store(false);
    g_websocket.disableAutomaticReconnection();
}

static void kz_ws_apply_auto_reconnect_policy(void)
{
    if (g_ws_auto_reconnect_allowed.load())
    {
        g_websocket.enableAutomaticReconnection();
    }
    else
    {
        g_websocket.disableAutomaticReconnection();
    }
}

static void kz_ws_build_hello(std::string& out)
{
    JSON_Value* data_val = json_value_init_object();
    JSON_Object* data_obj = json_value_get_object(data_val);

    krp_header header = kz_rp_get_header(); // runs on the WS thread

    json_object_set_string(data_obj, "plugin_version", MODULE_VERSION);
    json_object_set_string(data_obj, "plugin_checksum", kz_module_checksum());
    json_object_set_string(data_obj, "map_name", header.map.name);

    kz_ws_build_msg(WSMsgOut::HELLO, data_val, out, 0);
}

static bool kz_ws_send_text(const std::string& msg, int64_t msg_id);

static void kz_ws_onmessage(const ix::WebSocketMessagePtr& msg)
{
    switch(msg->type)
    {
        case ix::WebSocketMessageType::Open:
        {
            g_ws_auto_reconnect_allowed.store(true);
            g_websocket.enableAutomaticReconnection();
            kz_storage_init();
            kz_log(&g_ws_log, "[WS] Connection established.");
            ++g_ws_connection_epoch;
            g_websocket_state.store(WSState::Admitting);

            std::string hello;
            kz_ws_build_hello(hello);
            kz_ws_send_text(hello, 0);
            break;
        }
        case ix::WebSocketMessageType::Message:
        {
            const char* c_data = msg->str.c_str();
            JSON_Value* root_val = json_parse_string(c_data);
            if(!root_val)
            {
                kz_log(&g_ws_log, "[WS] Failed to parse json.");
                break;
            }
            if (json_value_get_type(root_val) != JSONObject)
            {
                kz_log(&g_ws_log, "[WS] Expected a JSON object, got type %d.", json_value_get_type(root_val));
                json_value_free(root_val);
                break;
            }

            JSON_Object* root_obj = json_value_get_object(root_val);
            int msg_type = (int)json_object_get_number(root_obj, "msg_type");
            int64_t msg_id = (int64_t)json_object_get_number(root_obj, "msg_id");
            if (kz_api_log_recv->value > 0.0f)
            {
                kz_log(&g_ws_log, "[WS] Received type=%d id=%lld", msg_type, static_cast<long long>(msg_id));
            }

            std::function<void()> fn = nullptr;
            auto it = g_callback_map.find(msg_type);
            if (it != g_callback_map.end())
            {
                fn = it->second(root_obj);
            }
            else
            {
                fn = kz_ws_ack_invalid(root_obj);
            }

            // A record is retired only after its handler has made the outcome durable.
            int64_t request_type = 0;
            std::string request;
            bool delete_msg = msg_id > 0 &&
                kz_storage_try_get_outgoing(msg_id, &request_type, &request) &&
                request_type != WSMsgOut::ADD_RECORD &&
                kz_ws_matches_ack(request_type, msg_type);
            if (fn)
            {
                auto start_time = std::chrono::steady_clock::now();
                while (!g_incoming_queue.try_push(std::move(fn)))
                {
                    auto curr_time = std::chrono::steady_clock::now();
                    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(curr_time - start_time).count();
                    if (elapsed >= 10)
                    {
                        delete_msg = false;
                        kz_log(&g_ws_log, "[WS] Incoming queue is full");
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                }
            }
            if (delete_msg && msg_id > 0)
            {
                kz_storage_delete(msg_id, StorageTable::outgoing_queue);
            }
            json_value_free(root_val);
            break;
        }
        case ix::WebSocketMessageType::Fragment:
        {
            break;
        }
        case ix::WebSocketMessageType::Ping:
        {
            //kz_log(&g_ws_log, "[WS] Ping.");
            break;
        }
        case ix::WebSocketMessageType::Pong:
        {
            //kz_log(&g_ws_log, "[WS] Pong.");
            break;
        }
        case ix::WebSocketMessageType::Close:
        {
            kz_ws_cancel_active_uploads();
            kz_storage_uninit();
            kz_log(&g_ws_log, "[WS] Connection closed (%d): %s", msg->closeInfo.code, msg->closeInfo.reason.c_str());
            // 1008 = policy violation (bad token, unknown plugin version, cutoff, etc.) — do not spin-reconnect.
            if (msg->closeInfo.code == 1008 || msg->closeInfo.code == 1003)
            {
                kz_ws_forbid_auto_reconnect();
                g_websocket_state.store(WSState::Disconnected);
            }
            else
            {
                g_websocket_state.store(WSState::Disconnected);
            }
            break;
        }
        case ix::WebSocketMessageType::Error:
        {
            kz_ws_cancel_active_uploads();
            kz_storage_uninit();
            kz_log(&g_ws_log, "[WS] Error occured (%d): %s", msg->errorInfo.http_status, msg->errorInfo.reason.c_str());
            switch(msg->errorInfo.http_status)
            {
                case 401:
                case 403:
                {
                    kz_ws_forbid_auto_reconnect();
                    g_websocket_state.store(WSState::Disconnected);
                    break;
                }
                case 429:
                case 500:
                case 502:
                {
                    g_websocket.setMinWaitBetweenReconnectionRetries(10000);
                    g_websocket.setMaxWaitBetweenReconnectionRetries(30000);
                    g_websocket_state.store(WSState::DisconnectedButWorthRetrying);
                    break;
                }
                default:
                {
                    g_websocket_state.store(WSState::DisconnectedButWorthRetrying);
                    break;
                }
            }
            break;
        }
    }
}
void kz_ws_init()
{
    kz_log_addq(&g_ws_log);
    ix::initNetSystem();
    kz_ws_start_download_worker();
}
void kz_ws_uninit(void)
{
    kz_ws_stop();
    kz_ws_stop_download_worker();
    ix::uninitNetSystem();
}
void kz_ws_reset_auto_reconnect_policy(void)
{
    g_ws_auto_reconnect_allowed.store(true);
}

void kz_ws_start(std::string url, std::string token)
{
    if (url.empty() || token.empty())
    {
        return;
    }
    if (url.rfind("wss://", 0) != 0)
    {
        if (url.rfind("ws://", 0) == 0)
        {
            kz_log(nullptr, "[WS] Refusing ws:// — kz_api_url must use wss:// to protect the bearer token");
        }
        else
        {
            kz_log(nullptr, "[WS] Invalid kz_api_url (expected wss://...)");
        }
        return;
    }

    ix::SocketTLSOptions tls_options;
    tls_options.caFile = std::filesystem::path("cstrike/addons/amxmodx/data/kz_global/cacert.pem").string();


    ix::WebSocketHttpHeaders headers; 
    headers["Authorization"] = std::string("Bearer ") + token;

    g_websocket.setUrl(url);
    g_websocket.setTLSOptions(tls_options);
    g_websocket.setExtraHeaders(headers);
    g_websocket.enablePerMessageDeflate();
    g_websocket.setOnMessageCallback(kz_ws_onmessage);
    kz_ws_apply_auto_reconnect_policy();
    g_websocket_state.store(WSState::Initialized);
    g_websocket.start();
}
void kz_ws_stop(void)
{
    g_websocket.stop();
}
void kz_ws_build_msg(int type, JSON_Value* data_val, std::string& msg, int64_t msg_id, kz::queue<log_entry>* log_queue)
{
    JSON_Value* root_val = json_value_init_object();
    JSON_Object* root_obj = json_value_get_object(root_val);

    json_object_set_number(root_obj, "msg_type", type);
    json_object_set_number(root_obj, "msg_id", (double)msg_id);

    data_val ? json_object_set_value(root_obj, "data", data_val) : json_object_set_null(root_obj, "data");

    char* serialized = json_serialize_to_string(root_val);
    if(serialized)
    {
        msg = serialized;
        json_free_serialized_string(serialized);
    }
    else
    {
        kz_log(log_queue, "[WS] Failed to serialize json (msg_type: %d)", type);
    }
    json_value_free(root_val);
}
retry_msg kz_ws_store_msg(int type, JSON_Value* data_val, kz::queue<log_entry>* log_queue)
{
    std::unique_ptr<JSON_Value, decltype(&json_value_free)> data(data_val, json_value_free);
    return kz_storage_save(type, StorageTable::outgoing_queue, [&](int64_t id) {
        std::string message;
        kz_ws_build_msg(type, data.release(), message, id, log_queue);
        return message;
    });
}

void kz_ws_queue_msg(std::shared_ptr<std::string> msg, int64_t msg_id)
{
    if(!msg || msg->empty())
    {
        kz_log(&g_ws_log, "[WS] Tried to queue empty message.");
        return;
    }
    if(!g_outgoing_queue.try_push(msg))
    {
        kz_log(&g_ws_log, "[WS] Failed to queue message [sid: %lld]: %s", msg_id, msg->c_str());
    }
    return;
}
bool kz_ws_send_msg(std::string& msg, int64_t msg_id)
{
    return g_websocket_state.load() == WSState::Connected && kz_ws_send_text(msg, msg_id);
}

static bool kz_ws_send_text(const std::string& msg, int64_t msg_id)
{
    if(msg.empty())
    {
        kz_log(&g_ws_log, "[WS] Tried to send empty message.");
        return false;
    }

    ix::WebSocketSendInfo result = g_websocket.sendUtf8Text(msg);
    if (!result.success)
    {
        kz_log(&g_ws_log, "[WS] Failed to send message [sid: %lld]: %s", msg_id, msg.c_str());
    }
    else if(kz_api_log_send->value > 0.0f)
    {
        kz_log(&g_ws_log, "[WS] Send: %s", msg.c_str());
    }
    return result.success;
}
