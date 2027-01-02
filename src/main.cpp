// STRedraw: re-syncs SlaveTats overlays natively when an actor's 3D loads.
// SlaveTats/JContainers bridging follows SlaveTatsMenu by 4x9M133
// (https://github.com/JerryZhousy/SlaveTatsMenu), see LICENSES/.
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <spdlog/sinks/basic_file_sink.h>

#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "SlaveTatsNG_Interface.h"
#include "JContainers/jc_interface.h"
#include "JContainers/jcontainers_constants.h"

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace
{
    // ---- JContainers ---------------------------------------------------
    const jc::root_interface* g_root = nullptr;
    void* g_domain = nullptr;
    RE::BSFixedString (*g_getStr)(void*, RE::TESForm*, RE::BSFixedString) = nullptr;
    void (*g_setInt)(void*, RE::TESForm*, RE::BSFixedString, std::int32_t) = nullptr;

    void BindJContainers()
    {
        if (!g_root) {
            SKSE::log::error("JContainers interface not received");
            return;
        }
        const auto* refl = g_root->query_interface<jc::reflection_interface>();
        const auto* dom = g_root->query_interface<jc::domain_interface>();
        if (!refl || !dom) {
            SKSE::log::error("JContainers reflection/domain unavailable");
            return;
        }
        g_domain = dom->get_default_domain();
        g_getStr = reinterpret_cast<decltype(g_getStr)>(refl->tes_function_of_class("getStr", "JFormDB"));
        g_setInt = reinterpret_cast<decltype(g_setInt)>(refl->tes_function_of_class("setInt", "JFormDB"));
        SKSE::log::info("JContainers bound: {}", g_domain && g_getStr && g_setInt);
    }

    // ---- redraw (game thread only) -------------------------------------
    enum class Kind { Redraw, Check, Equip };
    void Push(RE::FormID id, std::chrono::milliseconds delay, int retries = 5, Kind kind = Kind::Redraw,
        RE::FormID item = 0);

    bool HasTattoos(const slavetats::Addresses* st, RE::Actor* actor)
    {
        for (const char* area : { "Body", "Face", "Hands", "Feet" }) {
            const RE::BSFixedString name(area);
            for (int slot = 0; slot < 24; ++slot) {
                if (st->get_applied_tattoo_in_slot(actor, name, slot) > 0) {
                    return true;
                }
            }
        }
        return false;
    }

    // ---- diagnostics: what is actually on the body -----------------------
    void DumpGeometry(const char* node, RE::NiAVObject* obj)
    {
        auto* geo = obj ? obj->AsGeometry() : nullptr;
        if (!geo) {
            return;
        }
        auto* prop = geo->GetGeometryRuntimeData().properties[RE::BSGeometry::States::kEffect].get();
        auto* shader = netimmerse_cast<RE::BSLightingShaderProperty*>(prop);
        if (!shader || !shader->material) {
            SKSE::log::info("    {}: no lighting shader", node);
            return;
        }
        auto*       material = static_cast<RE::BSLightingShaderMaterialBase*>(shader->material);
        const char* texture = material->textureSet ?
                                  material->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) :
                                  nullptr;
        SKSE::log::info("    {}: hidden={} alpha={} texture={}", node, geo->GetAppCulled(), shader->alpha,
            texture ? texture : "(none)");
    }

    void Dump(RE::FormID id)
    {
        auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
        auto* root = actor ? actor->Get3D(false) : nullptr;
        if (!root) {
            return;
        }
        SKSE::log::info("  state of {:08X} {}", id, actor->GetName());
        for (const char* name : { "Body [Ovl0]", "Body [Ovl1]", "Feet [Ovl0]" }) {
            auto* obj = root->GetObjectByName(RE::BSFixedString(name));
            if (!obj) {
                SKSE::log::info("    {}: NODE MISSING", name);
                continue;
            }
            DumpGeometry(name, obj);
            if (auto* asNode = obj->AsNode()) {
                for (auto& child : asNode->GetChildren()) {
                    DumpGeometry(name, child.get());
                }
            }
        }
    }

    // ---- refresh body armour when the overlay nodes are missing ----------
    bool BodyNodeMissing(const slavetats::Addresses* st, RE::Actor* actor)
    {
        auto* root = actor->Get3D(false);
        if (!root) {
            return false;
        }
        for (int slot = 0; slot < 24; ++slot) {
            if (st->get_applied_tattoo_in_slot(actor, RE::BSFixedString("Body"), slot) <= 0) {
                continue;
            }
            const auto node = "Body [Ovl" + std::to_string(slot) + "]";
            if (!root->GetObjectByName(RE::BSFixedString(node.c_str()))) {
                return true;
            }
        }
        return false;
    }

    void Check(RE::FormID id)
    {
        Dump(id);
        const auto* st = slavetats::singleton::get()->iface;
        auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
        if (!st || !actor || !actor->Is3DLoaded() || !BodyNodeMissing(st, actor)) {
            return;
        }
        // at most once per pass, so a body that never gets nodes cannot loop
        static std::mutex                              lock;
        static std::map<RE::FormID, Clock::time_point> last;
        {
            std::scoped_lock l(lock);
            const auto it = last.find(id);
            if (it != last.end() && Clock::now() - it->second < 5s) {
                return;
            }
            last[id] = Clock::now();
        }
        if (actor->IsInCombat()) {
            SKSE::log::info("  {:08X}: nodes missing, in combat, left alone", id);
            return;
        }
        auto* armor = actor->GetWornArmor(RE::BGSBipedObjectForm::BipedObjectSlot::kBody);
        if (!armor) {
            SKSE::log::info("  {:08X}: nodes missing but no body armour to refresh", id);
            return;
        }
        SKSE::log::info("  {:08X}: nodes missing, re-equipping {}", id, armor->GetName());
        RE::ActorEquipManager::GetSingleton()->UnequipObject(actor, armor, nullptr, 1, nullptr, true, false, false);
        Push(id, 500ms, 0, Kind::Equip, armor->GetFormID());
    }

    void Equip(RE::FormID id, RE::FormID item)
    {
        auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
        auto* armor = RE::TESForm::LookupByID<RE::TESObjectARMO>(item);
        if (actor && armor) {
            RE::ActorEquipManager::GetSingleton()->EquipObject(actor, armor, nullptr, 1, nullptr, true, false, false);
            Push(id, 1500ms, 0, Kind::Redraw);  // sync again on the rebuilt body
        }
    }

    // returns false when the actor should be tried again later
    bool Redraw(RE::FormID id)
    {
        const auto* st = slavetats::singleton::get()->iface;
        if (!st || !g_domain || !g_getStr || !g_setInt) {
            return true;
        }
        auto* actor = RE::TESForm::LookupByID<RE::Actor>(id);
        if (!actor) {
            return true;
        }
        if (!actor->Is3DLoaded()) {
            return false;
        }
        if (!HasTattoos(st, actor)) {
            return true;
        }
        // An empty version makes SlaveTatsNG rebuild the ledger from the body
        // (colour/glow lost), so leave such actors alone.
        const RE::BSFixedString version = g_getStr(g_domain, actor, RE::BSFixedString(".SlaveTats.version"));
        if (!version.c_str() || !*version.c_str()) {
            SKSE::log::warn("{:08X} {}: no ledger version, skipped", id, actor->GetName());
            return true;
        }
        // synchronize_tattoos does nothing unless the actor is marked changed
        g_setInt(g_domain, actor, RE::BSFixedString(".SlaveTats.updated"), 1);
        const bool failed = st->synchronize_tattoos(actor, true);
        SKSE::log::info("{:08X} {}: sync {}", id, actor->GetName(), failed ? "FAILED" : "called");
        if (!failed) {
            Push(id, 1s, 0, Kind::Check);  // read the body back after the overrides ran
        }
        return true;
    }

    // ---- scheduler: independent of the Papyrus VM -----------------------
    struct Job
    {
        RE::FormID id;
        int        retries;
        Kind       kind;
        RE::FormID item;
    };
    struct Queue
    {
        std::mutex                            lock;
        std::condition_variable               cv;
        std::multimap<Clock::time_point, Job> jobs;
    };
    Queue& Q()
    {
        static Queue* q = new Queue();  // leaked on purpose (detached thread)
        return *q;
    }

    void Push(RE::FormID id, std::chrono::milliseconds delay, int retries, Kind kind, RE::FormID item)
    {
        {
            std::scoped_lock l(Q().lock);
            Q().jobs.emplace(Clock::now() + delay, Job{ id, retries, kind, item });
        }
        Q().cv.notify_one();
    }

    void Worker()
    {
        auto& q = Q();
        std::unique_lock l(q.lock);
        for (;;) {
            if (q.jobs.empty()) {
                q.cv.wait(l);
                continue;
            }
            const auto due = q.jobs.begin()->first;
            if (Clock::now() < due) {
                q.cv.wait_until(l, due);
                continue;
            }
            const Job job = q.jobs.begin()->second;
            q.jobs.erase(q.jobs.begin());
            l.unlock();
            SKSE::GetTaskInterface()->AddTask([job] {
                if (job.kind == Kind::Check) {
                    Check(job.id);
                } else if (job.kind == Kind::Equip) {
                    Equip(job.id, job.item);
                } else if (!Redraw(job.id) && job.retries > 0) {
                    Push(job.id, 2s, job.retries - 1);
                }
            });
            l.lock();
        }
    }

    // two passes: other mods may rebuild the body shortly after load
    void Schedule(RE::FormID id)
    {
        Push(id, 2s);
        Push(id, 10s);
    }

    class LoadSink : public RE::BSTEventSink<RE::TESObjectLoadedEvent>
    {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* e,
            RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
        {
            if (e && e->loaded && RE::TESForm::LookupByID<RE::Actor>(e->formID)) {
                Schedule(e->formID);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    void OnSlaveTats(SKSE::MessagingInterface::Message* m)
    {
        if (m && m->type == slavetats::interface::Interface) {
            slavetats::singleton::get()->iface = slavetats::Addresses::from_void(m->data);
            SKSE::log::info("SlaveTatsNG interface: {}", slavetats::singleton::get()->iface != nullptr);
        }
    }

    void OnJContainers(SKSE::MessagingInterface::Message* m)
    {
        if (m && m->type == static_cast<std::uint32_t>(jc::message_root_interface)) {
            g_root = jc::root_interface::from_void(m->data);
        }
    }

    void OnSKSE(SKSE::MessagingInterface::Message* m)
    {
        switch (m->type) {
        case SKSE::MessagingInterface::kPostLoad:
            SKSE::GetMessagingInterface()->RegisterListener("SlaveTatsNG", OnSlaveTats);
            SKSE::GetMessagingInterface()->RegisterListener(JC_PLUGIN_NAME, OnJContainers);
            break;
        case SKSE::MessagingInterface::kDataLoaded:
            {
                BindJContainers();
                static LoadSink sink;
                RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESObjectLoadedEvent>(&sink);
                std::thread(Worker).detach();
            }
            break;
        case SKSE::MessagingInterface::kPostLoadGame:
            if (auto* lists = RE::ProcessLists::GetSingleton()) {
                for (auto& handle : lists->highActorHandles) {
                    if (auto actor = handle.get()) {
                        Schedule(actor->GetFormID());
                    }
                }
                Schedule(0x14);
            }
            break;
        default:
            break;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse)
{
    SKSE::Init(skse);
    if (auto dir = SKSE::log::log_directory()) {
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>((*dir / "STRedraw.log").string(), true);
        auto log = std::make_shared<spdlog::logger>("STRedraw", std::move(sink));
        log->flush_on(spdlog::level::info);
        spdlog::set_default_logger(std::move(log));
    }
    SKSE::log::info("STRedraw loaded");
    return SKSE::GetMessagingInterface()->RegisterListener(OnSKSE);
}
