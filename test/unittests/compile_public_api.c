// Compile boundary: controllers need only this public header, with no private definitions.
#include "../../Core/HttpServer/include/appserver.h"
#if defined(APPSERVERTYPE_H) || defined(XPB_COMPAT_H) || defined(YASON_ELEMENT_H)
#error "The public API transitively exposed implementation headers"
#endif
// A complete request/response/configuration and opaque handles must remain usable.
void appserver_public_contract(Message* request, AppServerInfo* server, FunctionBindList* routes);
void appserver_public_contract(Message* request, AppServerInfo* server, FunctionBindList* routes)
{
    AppServerConfig config = appserver_config_default();
    config.Port = 0;
    request->Response = message_response_create_text(HTTP_STATUS_OK, "ok");
    (void)config; (void)server; (void)routes;
}
