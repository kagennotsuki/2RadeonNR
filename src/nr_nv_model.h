#pragma once
#include <atomic>
#include <cstdint>

namespace NrNvModel {
// UI publishes a versioned request. Only the worker owns the Feature transition.
using Ticket=std::uint64_t;
inline std::atomic<Ticket> requested{0};
inline std::atomic<int> applied{-1}; // confirmed by a completed evaluation
inline std::atomic<int> supported{-1}; // -1 while binding, 0 default only, 1 dual
inline std::atomic<int> failed{-1};
inline std::atomic<bool> busy{false};
inline int value(Ticket t){ return int(t & 3); }
inline int wanted(){ return value(requested.load()); }
inline void request(int preset){
    if(preset<0 || preset>2) preset=0;
    auto old=requested.load();
    while(value(old)!=preset){
        if(requested.compare_exchange_weak(old,((old & ~Ticket(3))+4) | Ticket(preset))){
            failed.store(-1);
            break;
        }
    }
}
inline int forSave(){
    const int confirmed=applied.load();
    return confirmed>=0 ? confirmed : wanted();
}
struct Transition {
    Ticket ticket=0;
    int active=0, previous=0;
    bool confirming=false, restoring=false;
    unsigned generation=0, untestedSlots=0;
    bool needsProof(unsigned slot) const {
        return confirming || (slot<8 && (untestedSlots & (1u<<slot))) || applied.load()<0;
    }
    bool needsChange(Ticket next) const {
        return !confirming && (restoring || value(next)!=active);
    }
    void reject(Ticket next,int fallback){
        auto expected=next;
        if(requested.compare_exchange_strong(expected,((next & ~Ticket(3))+4) | Ticket(fallback)))
            failed.store(value(next));
    }
    // Called after the last GPU use of every old slot.
    void begin(Ticket next){
        ticket=next;
        if(!restoring) previous=active;
        active=restoring ? previous : value(next);
        untestedSlots=0;
        confirming=true;
        busy.store(true);
        ++generation;
    }
    bool rollback(){
        if((!confirming && !untestedSlots) || restoring) return false;
        reject(ticket,previous);
        restoring=true;
        confirming=false;
        applied.store(-1);
        return true;
    }
    void complete(unsigned slot=0,unsigned count=1){
        // Later interleaved slots create their own Features on demand. Retain a
        // rollback target for these first uses, never for a failed restoration.
        if(confirming && !restoring) untestedSlots=(1u<<count)-1;
        untestedSlots &= ~(1u<<slot);
        applied.store(active);
        confirming=false;
        restoring=false;
        busy.store(false);
    }
};
inline Transition worker;
}
