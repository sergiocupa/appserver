//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Registro dos testes do WebRtc no Gerenciador de Testes do Visual Studio.
//
//  Unico arquivo C++ do projeto de teste, sem logica: cada grupo e um TEST_CLASS que inclui a
//  lista cases/<grupo>.inc, e cada linha CASE(...) vira um TEST_METHOD que chama a funcao C
//  por wrtc_test_run (que tambem acusa vazamento). Os mesmos casos rodam no Linux e no ARM
//  pelo executor.c.

#include "CppUnitTest.h"
#include <string>

extern "C" {
#include "cases.h"
#include "run_case.h"
}

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
    std::wstring width(const char* s)
    {
        std::string text(s ? s : "");
        return std::wstring(text.begin(), text.end());
    }

    void runs(WrtcCaseFn fn)
    {
        TestResult r;
        wrtc_test_run(fn, &r);
        if (r.ok && r.skipped) Logger::WriteMessage((L"SKIPPED: " + width(r.msg)).c_str());
        Assert::IsTrue(r.ok != 0, width(r.msg).c_str());
    }
}

#define CASE(group, name, function) TEST_METHOD(name) { runs(function); }
/* Caso longo (4.13): categoria "Longo" -- no Gerenciador de Testes, filtrar por Caracteristica para
 * tira-lo do "Executar todos"; no vstest, /TestCaseFilter:TestCategory!=Long. */
#define CASE_LONG(group, name, function)                         \
    BEGIN_TEST_METHOD_ATTRIBUTE(name)                           \
        TEST_METHOD_ATTRIBUTE(L"TestCategory", L"Long")        \
    END_TEST_METHOD_ATTRIBUTE()                                 \
    TEST_METHOD(name) { runs(function); }

namespace WebRtcTests
{
TEST_CLASS(Executor)
{
public:
#include "cases/executor.inc"
};

TEST_CLASS(Direct)
{
public:
#include "cases/direct.inc"
};

TEST_CLASS(Fec)
{
public:
#include "cases/fec.inc"
};

TEST_CLASS(Object)
{
public:
#include "cases/object.inc"
};

TEST_CLASS(Protection)
{
public:
#include "cases/protection.inc"
};

TEST_CLASS(Engine)
{
public:
#include "cases/engine.inc"
};

TEST_CLASS(Architecture)
{
public:
#include "cases/architecture.inc"
};

TEST_CLASS(Base)
{
public:
#include "cases/base.inc"
};

TEST_CLASS(Crypto)
{
public:
#include "cases/crypto.inc"
};

TEST_CLASS(Sdp)
{
public:
#include "cases/sdp.inc"
};

TEST_CLASS(Stun)
{
public:
#include "cases/stun.inc"
};

TEST_CLASS(Turn)
{
public:
#include "cases/turn.inc"
};

TEST_CLASS(Ice)
{
public:
#include "cases/ice.inc"
};

TEST_CLASS(Dtls)
{
public:
#include "cases/dtls.inc"
};

TEST_CLASS(Srtp)
{
public:
#include "cases/srtp.inc"
};

TEST_CLASS(Rtp)
{
public:
#include "cases/rtp.inc"
};

TEST_CLASS(Media)
{
public:
#include "cases/media.inc"
};

TEST_CLASS(Flow)
{
public:
#include "cases/flow.inc"
};

TEST_CLASS(Congestion)
{
public:
#include "cases/congestion.inc"
};

TEST_CLASS(Sctp)
{
public:
#include "cases/sctp.inc"
};

TEST_CLASS(Datachannel)
{
public:
#include "cases/datachannel.inc"
};

TEST_CLASS(Negotiation)
{
public:
#include "cases/negotiation.inc"
};

TEST_CLASS(Connection)
{
public:
#include "cases/connection.inc"
};

TEST_CLASS(Integration)
{
public:
#include "cases/integration.inc"
};

TEST_CLASS(Reference)
{
public:
#include "cases/reference.inc"
};

TEST_CLASS(Interop)
{
public:
#include "cases/interop.inc"
};

TEST_CLASS(Tools)
{
public:
#include "cases/tools.inc"
};
}
