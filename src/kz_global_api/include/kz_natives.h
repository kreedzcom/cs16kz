#ifndef KZ_NATIVES_H
#define KZ_NATIVES_H

extern void kz_api_notify_map_approval(bool approved);

typedef struct
{
    char szWR_Pro[128];
    char szWR_Noob[128];
    int map_props[3];
    bool updated;
} map_info_t;

extern int g_fwd_bot_run_started;
extern int g_fwd_bot_run_finished;
extern map_info_t g_current_map_info;
extern int kz_api_take_map_callback(int64_t msg_id);
extern void kz_api_cancel_map_callback(int64_t msg_id);
extern void kz_api_clear_map_callbacks();

extern void kz_api_add_forwards(void);
extern void kz_api_add_natives(void);
extern void kz_call_map_info_forward(int fwd, const char* map, const char* pro, const char* noob, int* map_props, size_t map_props_size);
#endif 
