// Compile boundary: transport has no dependency on HTTP, routing or JSON.
#include "../../appserver/src/net/net_servidor.h"
#if defined(APPSERVERTYPE_H) || defined(APPSERVER_TYPES_H) || defined(APPSERVER_H) || defined(YASON_ELEMENT_H) || defined(XPB_COMPAT_H)
#error "The generic transport inherited application/protocol implementation"
#endif
void appserver_transport_contract(const NetConfig* config, const NetProtocolo* protocol);
void appserver_transport_contract(const NetConfig* config, const NetProtocolo* protocol)
{
    (void)config; (void)protocol;
}
