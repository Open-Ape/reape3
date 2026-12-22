#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>

namespace {
constexpr uint32_t beginPc=0x101000u, endPc=0x101010u, callbackPc=0x101020u;
bool enabled, compiled;
unsigned callbacks, continuations;
void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
void begin(uint8_t*,R5900Context* c,PS2Runtime* rt){
    auto& ee=rt->eeScheduler();
    ee.addIrqHandler(false,3u,callbackPc,false,0u,0x734070u,0u);
    ee.setIrqCauseEnabled(false,3u,enabled);
    ee.postEvent(EeEvent{EeEventType::VBlankEnd,0u,0u});
    c->pc=endPc;
}
void callback(uint8_t*,R5900Context* c,PS2Runtime*){++callbacks;c->pc=0u;}
void finish(uint8_t*,R5900Context*,PS2Runtime* rt){++continuations;rt->requestStop();}

void beginVblank(uint8_t *, R5900Context *context, PS2Runtime *runtime)
{
    auto &ee = runtime->eeScheduler();
    ee.setGsVSyncCallback(callbackPc, 0, 0);
    ee.postEvent(EeEvent{EeEventType::VBlankStart, 0u, 0u});
    context->pc = endPc;
}

void missingVblank()
{
    auto runtime = std::make_unique<PS2Runtime>();
    require(runtime->memory().initialize(), "initialize VSync test");
    runtime->registerFunction(beginPc, beginVblank);
    runtime->registerFunction(endPc, finish);
    runtime->registerFunction(callbackPc, nullptr);
    continuations = 0;
    R5900Context context{};
    context.pc = beginPc;
    runtime->eeScheduler().reset(runtime->memory().getRDRAM(), context);
    runtime->eeScheduler().run();
    require(!continuations && runtime->isStopRequested(), "missing VSync callback silently skipped");
}
}
int main(){try{
    unsigned cases=0;
    for(bool mask:{false,true})for(bool available:{false,true}){
        enabled=mask;compiled=available;callbacks=continuations=0;
        auto rt=std::make_unique<PS2Runtime>();auto c=std::make_unique<R5900Context>();
        require(rt->memory().initialize(),"memory initialization failed");
        require(rt->missingFunctionPolicy()==PS2Runtime::MissingFunctionPolicy::Stop,"missing entries must stop by default");
        rt->registerFunction(beginPc,begin);rt->registerFunction(endPc,finish);
        rt->registerFunction(callbackPc,compiled?callback:nullptr);
        c->pc=beginPc;SET_GPR_U32(c.get(),29,0x1FFF000u);
        std::ostringstream captured;auto* previous=std::cerr.rdbuf(captured.rdbuf());
        try{rt->eeScheduler().reset(rt->memory().getRDRAM(),*c);rt->eeScheduler().run();}
        catch(...){std::cerr.rdbuf(previous);throw;}
        std::cerr.rdbuf(previous);
        const bool missing=enabled&&!compiled;
        if(continuations!=(missing?0u:1u)||callbacks!=(enabled&&compiled?1u:0u))
            std::cerr<<"enabled="<<enabled<<" compiled="<<compiled<<" continuations="<<continuations<<" callbacks="<<callbacks<<'\n'<<captured.str();
        require(continuations==(missing?0u:1u),"missing IRQ silently resumed the parent or masked IRQ stopped it");
        require(callbacks==(enabled&&compiled?1u:0u),"IRQ mask/available callback delivery mismatch");
        require((captured.str().find("[guest-branch:missing-target]")!=std::string::npos)==missing,"missing IRQ did not produce the standard missing-target diagnostic");
        if(missing)require(captured.str().find("101020")!=std::string::npos,"missing IRQ target absent from diagnostic");
        ++cases;
    }
    missingVblank();
    std::cout<<"PASS: "<<cases<<" IRQ cases and missing VSync callback\n";return 0;
}catch(const std::exception& e){std::cerr<<"FAIL: "<<e.what()<<'\n';return 1;}}
