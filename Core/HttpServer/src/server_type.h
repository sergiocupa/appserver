//  MIT License � Modified for Mandatory Attribution
//  
//  Copyright(c) 2025 Sergio Paludo
//
//  github.com/sergiocupa
//  
//  Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files, 
//  to use, copy, modify, merge, publish, distribute, and sublicense the software, including for commercial purposes, provided that:
//  
//     01. The original author�s credit is retained in all copies of the source code;
//     02. The original author�s credit is included in any code generated, derived, or distributed from this software, including templates, libraries, or code - generating scripts.
//  
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED.


// Private server implementation. Do not include from controllers or transport.
#ifndef APPSERVERTYPE_H
#define APPSERVERTYPE_H
#include "../include/appserver_types.h"
#include "atomics.h"
#include "thread_handler.h"
#include "memory_pool.h"
#include "utils/xpb_compat.h"
#include "../../../Libs/yason/yason/src/yason_element.h"
#ifdef __cplusplus
extern "C" {
#endif
    

    #define LIST_CREATE(TYPE, THIS) THIS = list_create(8, sizeof(TYPE))
    #define LIST_ADD(TYPE, THIS, ITEM) list_add(THIS, ITEM, sizeof(TYPE))

    // Split de um trecho de C-string (nao necessariamente terminado em NUL) por 1 char,
    // usando o string_split do xplatbase (que COPIA cada segmento). Retorna ListX de StringX*.
    static inline ListX* string_split_cstr(const char* s, int len, char token)
    {
        StringX _t; string_init(&_t);
        if (len > 0) string_appends(&_t, s, len, 0, len);
        ListX* r = string_split(&_t, token);
        string_release(&_t);
        return r;
    }
typedef struct _AppClientList AppClientList;
typedef struct _ClientData ClientData;
typedef struct _MessageEvent MessageEvent;
typedef struct _MessageEventList MessageEventList;
typedef struct _ThunkArgs ThunkArgs;
    typedef void (*MessageSenderCalback) (ResourceBuffer* object, MessageResultCallback callback, AppClientInfo* client);

    struct _MessageEventList
    {
		int MaxCount;
		int Count;
		MessageEvent** Items;
    };

    struct _MessageEvent
    {
        StringX UID;
        StringX OriginUID;
        bool WaitForCallback;
        MessageCommand LastCommand;
        MessageCommand CurrentStep;
		MessageResultCallback Callback;
        AppClientInfo* Client;
    };

    struct _ThunkArgs
    {
        MessageSenderCalback Sender;
        AppClientInfo*       Client;
    };




    struct HttpParser;   // http/http_parser.h




    struct _AppClientInfo
    {
        bool               IsConnected;
        bool               IsWebSocketMode;
        StringX            LocalHost;
        StringX            RemoteHost;
        void*              Handle;       // numero do socket: so para log
        AppServerInfo*     Server;
        struct HttpParser* Parser;
        struct NetConnection* Net;          // transporte (camada 1)
        struct HttpWs*     Ws;           // quadros WebSocket (modo WebSocket)
        struct AppChannel*   Channel;        // canal SSE aberto nesta conexao
        bool               InChannel;      // a conexao virou fluxo SSE: entrada e ignorada

        // Requisicoes que chegaram enquanto uma rota longa tinha a vez (http_connection.c).
        xmutex_t           Lock;
        Message**          Queue;
        int                QueueCount, QueueCap, QueueHead;
        bool               Busy;
        HttpStatusCode     PendingParserError; // under Lock; response waits for earlier requests
    };


    struct _AppClientList
    {
        int MaxCount;
        int Count;
        AppClientInfo** Items;
    };

    struct _ClientData
    {
        AppClientInfo* Client;
        void* DispatcherThread;

        int   Length;
        byte* Data;
    };
    typedef struct _FunctionBind
    {
        bool        IsWebApplication;
        bool        WithCallback;
		bool        IsEventEmitter;
        ListX Route;
        StringX      Extension;
        StringX      AbsPathWebContent;
        bool        IsLong;           // roda na pista longa (app_add_receiver_long)
        xatomic_int SlowRuns;          // execucoes recentes acima de Config.SlowRouteUs (0..8)
        volatile bool IsSlow;         // aprendida: rota curta que demora -> fora do reator
        ThunkArgs   Thung;
		MessageMatchReceiverCalback CallbackFunc;
    }
    FunctionBind;
    typedef struct _FunctionBindList
    {
        int Count;
        int MaxCount;
        FunctionBind** Items;
    }
    FunctionBindList;


    typedef struct _AppServerList
    {
        int Count;
        int MaxCount;
        AppServerInfo** Items;
    }
    AppServerList;
    // Onde uma requisicao roda (camada 3 decide, camada 2 executa):
    //   CURTA: na mesma thread que leu (o reator, no modo sincrono)
    //   LENTA: rota curta que demora (aprendido pelo tempo medido): numa tarefa do pool
    //   LONGA: na pista longa (app_add_receiver_long); a conexao espera a vez
    enum { ROUTE_SHORT = 0, ROUTE_SLOW = 1, ROUTE_LONG = 2 };
    struct _AppServerInfo
    {
        AppServerConfig           Config;   // copia; strings apontam para os campos abaixo
        char                      TempDir[1024];
        bool                      IsRunning;
        xatomic_int               ShuttingDown;
        int                       Port;
        StringX                    AgentName;
        ContentTypeOption         DefaultWebApiObjectType;
        StringX                    AbsLocal;
        ListX*              Prefix;
        struct NetServer*       Net;           // transporte: reator + conexoes
        struct Lane*             LongLane;    // rotas longas e jobs (utils/lane.c), criada no 1o uso
        RequestCallback           Dispatch;     // executa uma requisicao (camada 3)
        int                     (*Classify)(Message* m);   // ROUTE_SHORT / ROUTE_SLOW / ROUTE_LONG
        xmutex_t                  ClientsLock;
        AppClientList*            Clients;
        xmutex_t                  ChannelsLock;    // canais SSE abertos (heartbeat)
        struct AppChannel*          Channels;
        xmutex_t                  TopicsLock;   // topicos e jobs (app_topic.c)
        void*                     Topics;
        xatomic_int               SseLanes;     // diagnostico: pistas de entrega SSE mandadas ao pool
        xmutex_t                  ProfileLock;    // pedidos de performance (app_performance_profile_*)
        int                       ProfileRequests;
        FunctionBindList*         BindList;
        MessageEventList*         Events;
    };
    void appclient_list_add(AppClientList* list, AppClientInfo* cli);
    AppClientList* appclient_list_release(AppClientList* list);
    AppClientList* appclient_list_create();



    FunctionBind* bind_create(const char* route);
    FunctionBind* bind_create_to_extension(const char* extension);
    void bind_list_add(FunctionBindList* list, FunctionBind* bind);
    FunctionBind* bind_create(const char* route);



    void serverinfo_list_init(AppServerList* list);
    void serverinfo_list_release(AppServerList* list);
    void serverinfo_list_add(AppServerList* list, AppServerInfo* server);
    void serverinfo_release(AppServerInfo* server);
    AppServerInfo* serverinfo_create();
    void event_list_init(MessageEventList* list);
    MessageEventList* event_list_create();
    void event_list_add(MessageEventList* list, MessageEvent* item);
    MessageEventList* event_list_release(MessageEventList* list, bool only_data);
    void event_list_remove(MessageEventList* list, MessageEvent* item);
    void                 appclient_list_remove(AppClientList* list, AppClientInfo* cli);
void app_topics_release(AppServerInfo* server);
#ifdef __cplusplus
}
#endif
#endif // APPSERVERTYPE_H
