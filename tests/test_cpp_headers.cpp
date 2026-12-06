/**
 * @file test_cpp_headers.cpp
 * @brief Verifies every public header compiles as C++ (extern "C" guards)
 *        and that the C API is callable from C++.
 *
 * Compiled with a C++ compiler and linked against libcmod — this catches
 * missing extern "C", C-only keywords (e.g. `asm`, designated initializers
 * in headers), and implicit conversions that break C++ consumers.
 */

#include <cmod/cmod.h>
#include <cassert>
#include <cstring>
#include <cstdio>

int main()
{
    /* types + macros usable from C++ */
    cm_str_view_t sv = CM_STR_LIT("hello");
    assert(sv.len == 5 && std::strncmp(sv.data, "hello", 5) == 0);

    cm_error_t err;
    cm_error_init(&err, NULL);
    assert(err.code == CM_OK);

    /* config init chain callable */
    cm_client_config_t cfg;
    cm_client_config_init(&cfg);
    assert(cfg.struct_size == sizeof(cm_client_config_t));

    cm_endpoint_config_t ep;
    cm_endpoint_config_init(&ep);
    ep.id = CM_STR_LIT("ep");
    ep.base_url = CM_STR_LIT("http://127.0.0.1:1");
    ep.protocol = CM_PROTOCOL_OPENAI_CHAT;

    cm_model_config_t mc;
    cm_model_config_init(&mc);
    mc.id = CM_STR_LIT("m");
    mc.endpoint_id = CM_STR_LIT("ep");
    mc.remote_model = CM_STR_LIT("x");

    cm_chat_request_t req;
    cm_chat_request_init(&req);
    req.model_id = CM_STR_LIT("m");

    cm_generation_options_t gopts;
    cm_generation_options_init(&gopts);

    cm_tool_t tool;
    cm_tool_init(&tool);
    cm_tool_cleanup(&tool);

    cm_message_t msg;
    cm_message_init(&msg);
    cm_content_part_t part;
    cm_content_part_init(&part);
    part.type = CM_PART_TEXT;
    part.as.text = sv;

    cm_embed_request_t er;
    cm_embed_request_init(&er);
    cm_rerank_request_t rr;
    cm_rerank_request_init(&rr);

    cm_http_client_config_t hcfg;
    cm_http_client_config_init(&hcfg);
    assert(cm_http_client_config_init != nullptr);

    cm_request_metrics_t m;
    (void)m;

    /* version string */
    const char* v = cm_version();
    assert(v && std::strlen(v) > 0);

    /* error strings */
    assert(cm_strerror(CM_OK) != nullptr);
    assert(cm_strerror(CM_ERR_TOO_LARGE) != nullptr);

    cm_error_cleanup(&err);
    std::printf("test_cpp_headers passed (cmod %s, C++ OK).\n", v);
    return 0;
}
