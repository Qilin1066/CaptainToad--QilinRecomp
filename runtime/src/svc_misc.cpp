// Small services that only need to answer "yes, fine": parental controls, logging, power.
#include <cstdlib>
#include <cstring>
#include <memory>
#include "ipc.h"
#include "process.hpp"

namespace nx {

namespace {

std::shared_ptr<Service> make(const char* name, std::function<void(Service&)> setup = {}) {
    auto s = std::make_shared<Service>(name);
    if (setup) setup(*s);
    return s;
}

std::shared_ptr<Service> parental_control() {
    return make("IParentalControlService", [](Service& s) {
        s.cmds[1] = [](IpcCtx&) { return 0u; };                             // Initialize
        s.cmds[1403] = [](IpcCtx& c) { c.push<uint8_t>(0); return 0u; };  // IsRestrictionEnabled
        s.cmds[1001] = [](IpcCtx&) { return 0u; };                          // CheckFreeCommunicationPermission
    });
}

void pctl(Service& s) {
    s.cmds[0] = [](IpcCtx& c) { c.push_object(parental_control()); return 0u; };  // CreateService
    s.cmds[1] = [](IpcCtx& c) { c.push_object(parental_control()); return 0u; };  // CreateServiceWithoutInitialize
}

ServiceRegistrar r_pctl("pctl", [] { return make("pctl", pctl); });
ServiceRegistrar r_pctl_s("pctl:s", [] { return make("pctl:s", pctl); });
ServiceRegistrar r_pctl_a("pctl:a", [] { return make("pctl:a", pctl); });
ServiceRegistrar r_pctl_r("pctl:r", [] { return make("pctl:r", pctl); });

ServiceRegistrar r_lm("lm", [] {
    return make("lm", [](Service& s) {
        s.cmds[0] = [](IpcCtx& c) { c.push_object(make("ILogger")); return 0u; };  // OpenLogger
    });
});

// Play reports (the console's telemetry): taken and dropped. Answered, so the stub report keeps to real gaps.
ServiceRegistrar r_prepo_u("prepo:u", [] {
    return make("prepo:u", [](Service& s) {
        s.cmds[10100] = [](IpcCtx&) { return 0u; };  // SaveReport
        s.cmds[10101] = [](IpcCtx&) { return 0u; };  // SaveReportWithUser
        s.cmds[10102] = [](IpcCtx&) { return 0u; };  // SaveReport (3.0.0+)
        s.cmds[10103] = [](IpcCtx&) { return 0u; };  // SaveReportWithUser (3.0.0+)
        s.cmds[10104] = [](IpcCtx&) { return 0u; };  // SaveReport (6.0.0+)
        s.cmds[10105] = [](IpcCtx&) { return 0u; };  // SaveReportWithUser (6.0.0+)
    });
});

// Add-on content: the game's nn::aoc calls are answered on the host (hle_system.cpp); the session it opens first
// needs no commands of its own.
ServiceRegistrar r_aoc_u("aoc:u", [] { return make("aoc:u"); });

ServiceRegistrar r_apm("apm", [] {
    return make("apm", [](Service& s) {
        s.cmds[0] = [](IpcCtx& c) { c.push_object(make("ISession")); return 0u; };  // OpenSession
        s.cmds[1] = [](IpcCtx& c) {  // GetPerformanceMode: boost (docked); normal (handheld)
            c.push<uint32_t>(handheld() ? 0 : 1);
            return 0u;
        };
    });
});

}  // namespace

}  // namespace nx
