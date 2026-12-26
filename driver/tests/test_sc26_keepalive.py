#!/usr/bin/env python3
"""Execute production keep-alive functions with deterministic Windows/VHF fakes.

Tests scheduling/lifetime logic, not WDK compatibility or real timer precision:
the tick, arming, the take-time clock stamp (mark_sc26_report_taken), the
sequence numbering, and the report pump helpers run as written in
driver.cpp against a pump fake with the production take order. That includes
the pacing of state reports: while the worker runs, only the tick sends them
(sc26_holds_state), so a client's packet timing never reaches the wire, and
the touch path (submit_touch_state) keeps a pad's last MOVE ahead of the lift.
Pass --baseline to compare against the checked-out commit before local edits.
"""
import pathlib
import re
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
source = (subprocess.check_output(['git', 'show', 'HEAD:driver/src/driver.cpp'], cwd=ROOT, text=True)
          if '--baseline' in sys.argv else (ROOT/'driver/src/driver.cpp').read_text())

def function(signature):
    start = source.index(signature + ' {')
    end = source.index('{', start)
    depth = 1
    while depth:
        end += 1
        depth += (source[end] == '{') - (source[end] == '}')
    return source[start:end+1]

def constant(name):
    # Copy the real timing values as well as the real functions. A fake that
    # equates the early-wake threshold with the tick can hide cadence bugs.
    match = re.search(r'^constexpr [^\n]*\b' + re.escape(name) + r'\s*=[^\n]*;', source, re.MULTILINE)
    if match is None:
        raise ValueError('Production constant not found: ' + name)
    return match.group(0)

prefix = r'''
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <tuple>
#include <cstdio>
#include <cassert>
#include <functional>
using HANDLE=void*; using VHFHANDLE=void*; using LONGLONG=long long; using LONG=std::int32_t; using ULONG=std::uint32_t;
using UCHAR=std::uint8_t; using PUCHAR=std::uint8_t*; using PVOID=void*;
using NTSTATUS=int; struct LARGE_INTEGER{long long QuadPart;};
#define FALSE 0
#define INFINITE 0xffffffff
#define THREAD_PRIORITY_HIGHEST 2
#define STATUS_SUCCESS 0
#define STATUS_DEVICE_NOT_READY (-1)
#define STATUS_INVALID_PARAMETER (-2)
#define STATUS_NOT_SUPPORTED (-3)
#define NT_SUCCESS(s) ((s)==0)
struct HID_XFER_PACKET{PUCHAR reportBuffer; ULONG reportBufferLen; UCHAR reportId;};
int batteries_enqueued=0,states_enqueued=0,submitted=0; NTSTATUS vhf_submit_status=0; UCHAR last_submitted_id=0;
HID_XFER_PACKET* last_packet=nullptr; PUCHAR last_buffer=nullptr;
// Runs once inside the next submit, where VHF may call back (readiness) and other threads may run (the tick).
std::function<void()> during_submit;
NTSTATUS VhfReadReportSubmit(VHFHANDLE h,HID_XFER_PACKET* p){assert(h==(void*)1);last_submitted_id=p->reportId;last_packet=p;last_buffer=p->reportBuffer;++submitted;
 if(during_submit){auto inside=std::move(during_submit);during_submit=nullptr;inside();}
 return vhf_submit_status;}
namespace lvg { constexpr int k_max_controllers=2;
namespace driver {
 enum class report_kind {continuous,transition,aside};
 struct report_buffer {std::uint8_t data[64]; std::uint32_t length; std::uint8_t report_id;};
 struct sc26_state {uint64_t last_report_us=0; uint64_t last_battery_us=0; int pad=0; /* a touched pad's position, 0 = not touched */};
 struct ds4_state{}; struct ds5_state{}; struct switch_state{};
 using sc26_input_report=int; struct sc26_battery_report{int value;};
 // A touched pad shows in the report; untouched, the report is the input state.
 void sc26_tick(sc26_state*, uint64_t){} int encode_sc26_input(int state,sc26_state* s){return s->pad?s->pad:state;}
 sc26_battery_report encode_sc26_battery(const sc26_state&){return {7};}
 constexpr std::uint8_t k_sc26_input_report_id=0x42; constexpr std::uint8_t k_sc26_battery_report_id=0x43;
 // sc26_usb.h pins the real offset (offsetof(input_report, imu_timestamp) == 30).
 constexpr std::size_t k_sc26_timestamp_offset=30;
 // The production pump's contract: transitions and asides are taken in the
 // order queued and before the latest continuous snapshot, a transition
 // supersedes a waiting snapshot, a take clears readiness, nothing is taken
 // while VHF has no read pending, take_unless leaves a report with the
 // held id (and what is queued behind it) where it is, a promoted
 // snapshot joins the back of the ordered queue, and transition_queued
 // does not count asides.
 struct fake_pump {bool ready_=false; /* like production reset(): VHF grants the first submission too */ bool have_latest=false; report_buffer latest{}; report_buffer ordered[8]{}; bool ordered_aside[8]{}; int ordered_count=0;
  bool ready() const {return ready_;} void set_ready(){ready_=true;}
  bool enqueue(const void* d,ULONG len,UCHAR id,report_kind k){report_buffer b{};assert(len<=sizeof(b.data));memcpy(b.data,d,len);b.length=len;b.report_id=id;
   if(k==report_kind::aside){assert(ordered_count<8);ordered_aside[ordered_count]=true;ordered[ordered_count++]=b;if(id==k_sc26_battery_report_id)++batteries_enqueued;}
   else if(k==report_kind::transition){assert(ordered_count<8);have_latest=false;ordered_aside[ordered_count]=false;ordered[ordered_count++]=b;if(id==k_sc26_input_report_id)++states_enqueued;}
   else{latest=b;have_latest=true;if(id==k_sc26_input_report_id)++states_enqueued;}return true;}
  bool promote_latest_to_transition(){if(!have_latest)return true;assert(ordered_count<8);have_latest=false;ordered_aside[ordered_count]=false;ordered[ordered_count++]=latest;return true;}
  bool transition_queued() const {for(int i=0;i<ordered_count;++i)if(!ordered_aside[i])return true;return false;}
  report_buffer in_flight_{};
  // Like the production pump: the taken report lives in pump-owned storage VHF may read after submit.
  report_buffer* take(){if(!ready_)return nullptr;
   if(ordered_count){in_flight_=ordered[0];for(int i=1;i<ordered_count;++i){ordered[i-1]=ordered[i];ordered_aside[i-1]=ordered_aside[i];}--ordered_count;ready_=false;return &in_flight_;}
   if(have_latest){in_flight_=latest;have_latest=false;ready_=false;return &in_flight_;}return nullptr;}
  report_buffer* take_unless(std::uint8_t held){if(!ready_)return nullptr;
   const report_buffer* next=ordered_count?&ordered[0]:have_latest?&latest:nullptr;
   if(next==nullptr||next->report_id==held)return nullptr;
   return take();}};
}}
enum class slot_state{empty,starting,active,stopping};
struct device_context;
struct controller_slot {device_context* parent=nullptr; slot_state state=slot_state::active; int selected_profile=1;
 bool have_last_input=true; VHFHANDLE vhf=(void*)1; int last_input=42; std::uint8_t sc26_wire_sequence=0; bool sc26_report_owed=false;
 lvg::driver::fake_pump pump; lvg::driver::sc26_state sc26; int submits_in_flight=0; HID_XFER_PACKET read_transfer{};
 lvg::driver::ds4_state ds4; lvg::driver::ds5_state ds5; lvg::driver::switch_state switch_pro;};
struct device_context {controller_slot controllers[2]; bool stopping=false,powered=true,sc26_timer_running=true,sc26_timer_parked=false;
 HANDLE sc26_keepalive_timer=(void*)1,sc26_keepalive_thread=nullptr,sc26_keepalive_stop=(void*)1;
 // The production admission gate (accepts_vhf_callbacks) reads the device through the slot.
 device_context(){for(auto& s:controllers)s.parent=this;}};
// PRODUCTION_TIMING_CONSTANTS
uint64_t clock_us=0; long long timer_due=0; bool locked=false,inspect_release=false,protected_release=false;
int arms=0; device_context *joining=nullptr;
uint64_t now_us(){return clock_us;} bool is_steam_controller(int p){return p==1;}
void lock_context(device_context*){assert(!locked);locked=true;}
void unlock_context(device_context* c){assert(locked);locked=false;
 if(inspect_release){protected_release=c->controllers[0].submits_in_flight>0 && c->controllers[1].submits_in_flight>0;inspect_release=false;}}
bool SetWaitableTimer(HANDLE,LARGE_INTEGER* d,int,void*,void*,int){timer_due=d->QuadPart;++arms;return true;}
void arm_sc26_keepalive(device_context *const context) noexcept;
// Counted only, unless a block installs the production pump entry to follow a report onto the wire.
std::function<NTSTATUS(controller_slot&,lvg::driver::report_kind)> profile_report;
int submit_profile_report(device_context*,controller_slot& s,lvg::driver::report_kind k=lvg::driver::report_kind::continuous){
 if(profile_report)return profile_report(s,k);
 ++submitted;return 0;}
// submit_motion_state scaffolding: the fold always applies; the slot is the SC26 one.
using WDFFILEOBJECT=void*; int lifetime_locks=0;
void lock_lifetime(device_context*){++lifetime_locks;} void unlock_lifetime(device_context*){--lifetime_locks;}
NTSTATUS begin_state_update(device_context* c,WDFFILEOBJECT,int id,controller_slot** out){*out=&c->controllers[id];return 0;}
int pumped_asides=0;
NTSTATUS pump_report(device_context*,controller_slot&,const void*,ULONG,UCHAR id,lvg::driver::report_kind k){
 assert(id==lvg::driver::k_sc26_battery_report_id&&k==lvg::driver::report_kind::aside);++pumped_asides;return 0;}
namespace lvg { enum class profile {xbox_360,steam_controller,dualshock_4,dualsense,switch_pro}; // is_steam_controller: 1
 // PRODUCTION_TOUCH_EVENTS
 struct touch_state_request {int controller_id; std::uint8_t event_type; int position;};
 struct motion_state_request {int controller_id;};
 struct battery_state_request {int controller_id;};
 namespace driver {
  bool apply_ds4_touch(const touch_state_request&,ds4_state*){return true;}
  bool apply_ds5_touch(const touch_state_request&,ds5_state*){return true;}
  // Like production: a lift clears the contact, and a move never creates one.
  bool apply_sc26_touch(const touch_state_request& r,sc26_state* s){const auto e=static_cast<touch_event>(r.event_type);
   if(e==touch_event::up||e==touch_event::cancel||e==touch_event::cancel_all){s->pad=0;return true;}
   if(e!=touch_event::down&&!s->pad)return false;
   s->pad=r.position;return true;}
  bool apply_ds4_motion(const motion_state_request&,ds4_state*){return true;}
  bool apply_ds5_motion(const motion_state_request&,ds5_state*){return true;}
  bool apply_switch_motion(const motion_state_request&,switch_state*){return true;}
  bool apply_sc26_motion(const motion_state_request&,sc26_state*,uint64_t){return true;}
  bool apply_ds4_battery(const battery_state_request&,ds4_state*){return true;}
  bool apply_ds5_battery(const battery_state_request&,ds5_state*){return true;}
  bool apply_sc26_battery(const battery_state_request&,sc26_state*){return true;}
  bool apply_switch_battery(const battery_state_request&,switch_state*){return true;} } }
void SwitchToThread(){}
void WaitForSingleObject(HANDLE,unsigned){joining->sc26_timer_running=false;}
void CloseHandle(HANDLE){} void ResetEvent(HANDLE){} void CancelWaitableTimer(HANDLE){}
void sc26_keepalive_thread(void*){} HANDLE CreateThread(void*,int,void(*)(void*),void*,int,void*){return (void*)2;}
void SetThreadPriority(HANDLE,int){}
'''
suffix = r'''
int main(){int failures=0;
 auto check=[&](bool ok,const char* text){printf("%s %s\n",ok?"PASS":"FAIL",text);failures+=!ok;};
 device_context c;clock_us=3000;c.controllers[0].sc26.last_report_us=3000;c.controllers[1].sc26.last_report_us=3000;
 c.controllers[0].pump.set_ready();c.controllers[1].pump.set_ready(); // VHF granted the first read on both slots
 lock_context(&c);arm_sc26_keepalive(&c);unlock_context(&c);
 check(timer_due==-40000,"a fresh report arms the full 4ms tick, not the early-wake threshold");
 c.controllers[1].sc26.last_report_us=0;
 lock_context(&c);arm_sc26_keepalive(&c);unlock_context(&c);
 check(timer_due==-10000,"busy controller preserves idle controller's 4ms deadline");
 clock_us=8000;inspect_release=true;arms=0;sc26_keepalive_tick(&c);
 check(protected_release && submitted==2,"VHF handles have in-flight references before unlocking");
 check(arms==1,"the tick arms the timer once, not once per resent controller");
 check(batteries_enqueued==0,"battery is not queued while the driver clock is younger than a period");
 check(c.controllers[0].sc26.last_report_us==8000 && c.controllers[1].sc26.last_report_us==8000,
       "a resent state report stamps the keep-alive clock when it is taken");
 check(!c.controllers[0].pump.ready() && c.controllers[0].submits_in_flight==0,"a take clears readiness and the submit returns the in-flight count");
 // The readiness callbacks come back; the resend numbered the reports.
 c.controllers[0].pump.set_ready();c.controllers[1].pump.set_ready();
 check(c.controllers[0].sc26_wire_sequence==1,"a taken state report carries the wire sequence");
 clock_us=20000;c.controllers[0].pump.ready_=false;c.controllers[0].sc26.last_report_us=0;c.controllers[1].sc26.last_report_us=20000;
 submitted=0;batteries_enqueued=0;sc26_keepalive_tick(&c);
 check(submitted==0 && timer_due==-40000,"a slot without a pending VHF read is skipped and the timer idles at the tick");
 check(c.controllers[0].sc26_report_owed && !c.controllers[1].sc26_report_owed,"the skipped slot's due state report is owed, the fresh slot's is not");
 check(batteries_enqueued==0,"battery is not repeated inside its period");
 clock_us=8000+k_sc26_battery_period_us;c.controllers[1].sc26.last_report_us=clock_us;submitted=0;sc26_keepalive_tick(&c);
 check(batteries_enqueued==1 && submitted==1 && last_submitted_id==lvg::driver::k_sc26_battery_report_id,
       "battery period elapsed: the aside is queued and taken even without a state resend");
 check(c.controllers[1].sc26.last_report_us==clock_us && c.controllers[1].sc26_wire_sequence==1,
       "a battery aside neither moves the keep-alive clock nor consumes a wire sequence number");
 check(!c.controllers[1].pump.have_latest,"a battery-only tick queues no state snapshot");
 c.controllers[1].pump.ready_=false;arms=0;timer_due=0;sc26_keepalive_tick(&c);
 check(arms==0 && c.sc26_timer_parked && c.sc26_timer_running,"no reader on any controller parks the timer instead of re-arming it");
 lock_context(&c);arm_sc26_keepalive(&c);unlock_context(&c);
 check(!c.sc26_timer_parked && arms==1,"a readiness arm resumes a parked timer");
 c.controllers[0].pump.ready_=true;c.controllers[1].pump.ready_=true;
 // Input path: a snapshot queued while VHF has no read pending is not stamped;
 // the stamp lands when the readiness callback takes it.
 {auto& s=c.controllers[0];s.pump.ready_=false;s.sc26.last_report_us=1;s.sc26_wire_sequence=9;int report=42;
  s.sc26_report_owed=false; // the skipped tick above left one owed; this block is about the paced case
  VHFHANDLE vhf=nullptr;clock_us=50000;arms=0;
  lock_context(&c);auto st=pump_report_locked(&c,s,&report,sizeof(report),lvg::driver::k_sc26_input_report_id,lvg::driver::report_kind::continuous,&vhf);unlock_context(&c);
  check(NT_SUCCESS(st) && vhf==nullptr && s.sc26.last_report_us==1 && arms==0 && s.submits_in_flight==0,
        "a state report queued without a pending read is neither stamped nor armed");
  clock_us=52000;s.pump.set_ready();
  lock_context(&c);st=pump_report_locked(&c,s,nullptr,0,lvg::driver::k_sc26_input_report_id,lvg::driver::report_kind::continuous,&vhf);unlock_context(&c);
  check(NT_SUCCESS(st) && vhf==nullptr && s.pump.ready() && s.sc26.last_report_us==1 && s.submits_in_flight==0 && arms==0,
        "with the worker running a waiting state snapshot is left for the tick, readiness kept");
  lock_context(&c);st=pump_report_locked(&c,s,nullptr,0,lvg::driver::k_sc26_input_report_id,lvg::driver::report_kind::continuous,&vhf,true,true);unlock_context(&c);
  check(NT_SUCCESS(st) && vhf==s.vhf && s.submits_in_flight==1 && s.sc26_wire_sequence==10,
        "the take with a state report due gets the waiting snapshot and reserves the handle");
  check(s.pump.in_flight_.data[1]==9,"the sequence is stamped on the pump-owned buffer VHF reads");
  check(s.sc26.last_report_us==52000 && arms==1,"the keep-alive clock is stamped at take time and the timer re-armed");
  submitted=0;check(NT_SUCCESS(submit_taken(&c,s,vhf)) && submitted==1 && last_submitted_id==lvg::driver::k_sc26_input_report_id && s.submits_in_flight==0
        && last_packet==&s.read_transfer && last_buffer==s.pump.in_flight_.data && last_packet->reportBufferLen==s.pump.in_flight_.length,
        "submit_taken hands the taken report to VHF and releases the in-flight count");
  // The tick's rearm=false path leaves arming to the tick itself.
  s.pump.set_ready();arms=0;clock_us=60000;
  lock_context(&c);st=pump_report_locked(&c,s,&report,sizeof(report),lvg::driver::k_sc26_input_report_id,lvg::driver::report_kind::continuous,&vhf,false,true);unlock_context(&c);
  check(vhf==s.vhf && s.sc26.last_report_us==60000 && arms==0,"rearm=false stamps the clock but leaves the timer to the caller");
  std::ignore=submit_taken(&c,s,vhf);
  // A failed submit leaves the parked worker waiting for readiness.
  s.pump.set_ready();
  lock_context(&c);std::ignore=pump_report_locked(&c,s,&report,sizeof(report),lvg::driver::k_sc26_input_report_id,lvg::driver::report_kind::continuous,&vhf,false,true);unlock_context(&c);
  c.sc26_timer_parked=true;vhf_submit_status=-5;arms=0;
  check(!NT_SUCCESS(submit_taken(&c,s,vhf)) && !s.pump.ready() && s.submits_in_flight==0 && arms==0,
        "a failed submit leaves readiness and the parked keep-alive to VHF's callback");
  vhf_submit_status=0;c.sc26_timer_parked=false;}
 {// D22-02: the callback grants readiness, takes into pump-owned storage,
  // submits the slot-owned packet and resumes a parked keep-alive timer.
  auto& s=c.controllers[0];s.parent=&c;s.pump.ready_=false;s.submits_in_flight=0;s.sc26_wire_sequence=20;int report=43;
  check(s.pump.enqueue(&report,sizeof(report),lvg::driver::k_sc26_input_report_id,lvg::driver::report_kind::continuous),"a state queued while VHF holds no read");
  // Parked as a due tick without a reader parks it: with the state report owed.
  c.sc26_timer_parked=true;s.sc26_report_owed=true;arms=0;submitted=0;clock_us=70000;last_packet=nullptr;last_buffer=nullptr;
  evt_vhf_ready_for_next_report(&s);
  check(submitted==1 && last_packet==&s.read_transfer && last_buffer==s.pump.in_flight_.data && last_packet->reportId==lvg::driver::k_sc26_input_report_id,
        "the readiness callback submits the slot-owned packet over the pump-owned buffer");
  check(s.pump.in_flight_.data[1]==20 && s.sc26_wire_sequence==21,"the readiness callback stamps the wire sequence on the submitted buffer");
  check(s.submits_in_flight==0 && !s.pump.ready() && s.sc26.last_report_us==70000,"the take consumes readiness, releases the in-flight count and stamps the clock");
  check(arms==1 && !c.sc26_timer_parked,"a parked keep-alive timer resumes once on readiness");
  submitted=0;evt_vhf_ready_for_next_report(&s);
  check(submitted==0 && s.pump.ready(),"readiness with nothing queued stays granted for the next enqueue");
  evt_vhf_ready_for_next_report(nullptr);s.parent=nullptr;evt_vhf_ready_for_next_report(&s);
  check(submitted==0,"a null client context or an orphaned slot is ignored");s.parent=&c;s.pump.ready_=true;
  // Admission is the production gate: a Starting slot with a published handle is served
  // (VHF asks for reports from inside VhfStart), a draining or detached one is not.
  int report2=44;VHFHANDLE vhf=nullptr;
  s.state=slot_state::starting;lock_context(&c);auto st=pump_report_locked(&c,s,&report2,sizeof(report2),lvg::driver::k_sc26_input_report_id,lvg::driver::report_kind::continuous,&vhf,true,true);unlock_context(&c);
  check(NT_SUCCESS(st) && vhf==s.vhf && s.submits_in_flight==1,"a starting slot with a published handle already serves the pump");
  std::ignore=submit_taken(&c,s,vhf);s.pump.set_ready();
  s.state=slot_state::stopping;lock_context(&c);st=pump_report_locked(&c,s,&report2,sizeof(report2),lvg::driver::k_sc26_input_report_id,lvg::driver::report_kind::continuous,&vhf);unlock_context(&c);
  check(st==STATUS_DEVICE_NOT_READY && vhf==nullptr && s.submits_in_flight==0,"a draining slot refuses the pump");
  s.state=slot_state::active;auto handle=s.vhf;s.vhf=nullptr;submitted=0;evt_vhf_ready_for_next_report(&s);
  check(submitted==0 && s.pump.ready(),"readiness on a detached slot neither takes nor touches readiness");
  s.vhf=handle;s.pump.ready_=true;}
 {// State reports leave on the tick only. A client's packets arrive in bursts and gaps; a
  // report per packet handed Steam those intervals (a trackpad step 0.3 ms after the last
  // report reads as a flick), so with the worker running an update is queued, not sent.
  using lvg::driver::report_kind; const UCHAR state_id=lvg::driver::k_sc26_input_report_id, battery_id=lvg::driver::k_sc26_battery_report_id;
  device_context p; auto& s=p.controllers[0]; p.controllers[1].state=slot_state::empty;
  VHFHANDLE vhf=nullptr;
  auto queue=[&](int value,report_kind kind,UCHAR id){lock_context(&p);auto st=pump_report_locked(&p,s,&value,sizeof(value),id,kind,&vhf);unlock_context(&p);
   const bool have=NT_SUCCESS(st)&&vhf!=nullptr;
   if(have)std::ignore=submit_taken(&p,s,vhf);
   return have;};
  auto first_int=[](const lvg::driver::report_buffer& b){return (int)b.data[0];};
  s.pump.set_ready();clock_us=10100000;s.sc26.last_report_us=10100000;submitted=0;arms=0;s.sc26.last_battery_us=10100000;
  check(!queue(1,report_kind::continuous,state_id) && submitted==0 && s.pump.ready() && s.sc26.last_report_us==10100000 && arms==0,
        "a state update with a read pending waits for the tick");
  clock_us=10100300;
  check(!queue(2,report_kind::transition,state_id) && submitted==0 && s.pump.ready(),
        "a button or touch edge waits for the tick too");
  evt_vhf_ready_for_next_report(&s);
  check(submitted==0 && s.pump.ready(),"the readiness callback leaves a paced state report queued");
  clock_us=10104000;sc26_keepalive_tick(&p);
  check(submitted==1 && last_submitted_id==state_id && first_int(s.pump.in_flight_)==2 && s.sc26.last_report_us==10104000,
        "the tick sends the queued edge first");
  s.pump.set_ready();clock_us=10104200;
  check(!queue(3,report_kind::continuous,state_id) && submitted==1,"an update right after a report is not sent 0.2 ms behind it");
  clock_us=10108000;sc26_keepalive_tick(&p);
  check(submitted==2 && first_int(s.pump.in_flight_)==42 && s.sc26.last_report_us==10108000,
        "the next tick sends the state as encoded at the tick, one tick after the edge");
  // Asides are not paced, and do not jump a state report that is waiting.
  s.pump.set_ready();clock_us=10109000;
  check(queue(7,report_kind::aside,battery_id) && submitted==3 && last_submitted_id==battery_id && s.sc26.last_report_us==10108000,
        "an aside with nothing ahead of it goes out at once and does not move the cadence clock");
  s.pump.set_ready();
  check(!queue(4,report_kind::transition,state_id) && !queue(8,report_kind::aside,battery_id) && submitted==3,
        "an aside behind a waiting edge waits with it");
  clock_us=10112000;sc26_keepalive_tick(&p);
  check(submitted==4 && last_submitted_id==state_id && first_int(s.pump.in_flight_)==4 && !s.sc26_report_owed,"the tick sends the edge");
  evt_vhf_ready_for_next_report(&s);
  check(submitted==5 && last_submitted_id==battery_id,"the aside follows on the readiness callback");
  // A tick that finds an aside next in line still owes the state report.
  s.pump.set_ready();
  {int aside=9;check(s.pump.enqueue(&aside,sizeof(aside),battery_id,report_kind::aside),"an aside queued ahead of the tick");}
  clock_us=10116000;sc26_keepalive_tick(&p);
  check(submitted==6 && last_submitted_id==battery_id && s.sc26_report_owed && s.sc26.last_report_us==10112000,
        "a due tick that takes an aside leaves the state report owed");
  clock_us=10116050;evt_vhf_ready_for_next_report(&s);
  check(submitted==7 && last_submitted_id==state_id && !s.sc26_report_owed && s.sc26.last_report_us==10116050,
        "the owed state report follows on the readiness callback and settles the debt");
  // A tick without a pending read owes a report only when one was due: 1 ms after the last
  // report nothing is owed, or the next update would follow that report at once.
  clock_us=10117000;sc26_keepalive_tick(&p);
  check(submitted==7 && !s.sc26_report_owed,"a tick without a pending read right after a report owes nothing");
  // A due tick without a pending read owes the report; the reader's return sends it at once.
  clock_us=10120050;sc26_keepalive_tick(&p);
  check(submitted==7 && s.sc26_report_owed && p.sc26_timer_parked,"a due tick without a pending read owes the state report");
  p.sc26_timer_parked=false; // another controller would keep the worker running
  check(!queue(5,report_kind::transition,state_id) && submitted==7,"nothing is taken while VHF has no read pending");
  clock_us=10121000;evt_vhf_ready_for_next_report(&s);
  check(submitted==8 && last_submitted_id==state_id && first_int(s.pump.in_flight_)==5 && !s.sc26_report_owed && s.sc26.last_report_us==10121000,
        "the owed edge goes out when the reader returns");
  s.pump.set_ready();clock_us=10121100;
  check(!queue(6,report_kind::continuous,state_id) && submitted==8,"and the cadence holds again afterwards");
  // A battery-only tick (state sent less than the early-wake threshold ago) leaves queued state alone.
  s.sc26.last_battery_us=0;clock_us=10122000;s.sc26.last_report_us=10121000;
  {int edge=11;check(s.pump.enqueue(&edge,sizeof(edge),state_id,report_kind::transition),"an edge queued before a battery-only tick");}
  sc26_keepalive_tick(&p);
  check(submitted==8 && s.pump.ready() && !s.sc26_report_owed,"a battery-only tick does not pull a state report forward");
  clock_us=10125000;sc26_keepalive_tick(&p);
  check(submitted==9 && last_submitted_id==state_id && first_int(s.pump.in_flight_)==11,"the edge leaves on its own tick");
  evt_vhf_ready_for_next_report(&s);
  check(submitted==10 && last_submitted_id==battery_id,"the battery report follows it");
  // Without a worker to pace them, reports go out as they are queued.
  s.pump.set_ready();p.sc26_timer_parked=true;arms=0;clock_us=10130000;
  check(queue(12,report_kind::continuous,state_id) && submitted==11 && arms==1 && !p.sc26_timer_parked && s.sc26.last_report_us==10130000,
        "a parked worker does not hold a report: it is sent and restarts the cadence");
  s.pump.set_ready();p.sc26_timer_running=false;
  check(queue(13,report_kind::continuous,state_id) && submitted==12,"no running worker: sent at once");
  s.pump.set_ready();p.sc26_timer_running=true;p.sc26_keepalive_timer=nullptr;
  check(queue(14,report_kind::continuous,state_id) && submitted==13,"no timer: sent at once");
  p.sc26_keepalive_timer=(void*)1;s.pump.set_ready();s.selected_profile=(int)lvg::profile::dualsense;
  check(queue(15,report_kind::continuous,state_id) && submitted==14,"other profiles are never held");
  s.selected_profile=1;
  // The report's own clock is the time it leaves, not the time it was encoded.
  s.pump.set_ready();std::uint8_t wire[46]{};wire[0]=state_id;const std::uint32_t encoded_at=10140000;memcpy(wire+30,&encoded_at,4);
  check(s.pump.enqueue(wire,sizeof(wire),state_id,report_kind::transition),"a full-size edge encoded at arrival");
  clock_us=10143900;lock_context(&p);std::ignore=pump_report_locked(&p,s,nullptr,0,state_id,report_kind::continuous,&vhf,false,true);unlock_context(&p);
  std::uint32_t stamped=0;memcpy(&stamped,s.pump.in_flight_.data+30,4);std::uint32_t on_wire=0;memcpy(&on_wire,s.read_transfer.reportBuffer+30,4);
  check(vhf==s.vhf && stamped==10143900 && on_wire==10143900,"a queued report is stamped with the time it leaves");
  std::ignore=submit_taken(&p,s,vhf);
  std::uint8_t aside_wire[46]{};aside_wire[0]=battery_id;s.pump.set_ready();
  check(s.pump.enqueue(aside_wire,sizeof(aside_wire),battery_id,report_kind::aside),"a full-size aside");
  lock_context(&p);std::ignore=pump_report_locked(&p,s,nullptr,0,battery_id,report_kind::aside,&vhf);unlock_context(&p);
  memcpy(&stamped,s.pump.in_flight_.data+30,4);
  check(vhf==s.vhf && stamped==0,"only the state report carries the clock");
  std::ignore=submit_taken(&p,s,vhf);
  // The submit guard and the pacing together. While a submit is inside VHF nothing is taken;
  // when it returns, the credit VHF granted meanwhile serves an aside at once and leaves a
  // paced state report to the tick.
  s.pump.set_ready();clock_us=10150000;s.sc26.last_report_us=10150000;s.sc26.last_battery_us=10150000;submitted=0;
  during_submit=[&]{evt_vhf_ready_for_next_report(&s);
   check(submitted==1 && s.pump.ready() && s.submits_in_flight==1,"readiness during a submit grants credit and takes nothing");
   check(!queue(21,report_kind::transition,state_id) && submitted==1,"an edge queued during a submit is not taken");};
  check(queue(31,report_kind::aside,battery_id) && submitted==1 && s.pump.ready() && s.submits_in_flight==0 && s.sc26.last_report_us==10150000,
        "when the submit returns the paced edge is still left for the tick");
  clock_us=10154000;sc26_keepalive_tick(&p);
  check(submitted==2 && last_submitted_id==state_id && first_int(s.pump.in_flight_)==21 && s.sc26.last_report_us==10154000,"and the tick sends it");
  s.pump.set_ready();
  during_submit=[&]{evt_vhf_ready_for_next_report(&s);
   check(!queue(33,report_kind::aside,battery_id) && submitted==3,"an aside queued during a submit waits for it to return");};
  check(queue(32,report_kind::aside,battery_id) && submitted==4 && last_submitted_id==battery_id && first_int(s.pump.in_flight_)==33 && s.submits_in_flight==0,
        "then goes out on the credit VHF granted meanwhile");
  // A tick that finds a submit in flight cannot take its state report: it is owed, and
  // follows when that submit returns instead of waiting for another tick.
  s.pump.set_ready();
  during_submit=[&]{evt_vhf_ready_for_next_report(&s);clock_us=10158000;sc26_keepalive_tick(&p);
   check(submitted==5 && s.sc26_report_owed && s.submits_in_flight==1 && s.sc26.last_report_us==10154000,
         "a due tick that finds a submit in flight takes nothing and owes the state report");};
  check(queue(34,report_kind::aside,battery_id) && submitted==6 && last_submitted_id==state_id && first_int(s.pump.in_flight_)==42
        && !s.sc26_report_owed && s.submits_in_flight==0 && s.sc26.last_report_us==10158000,
        "the owed state report follows when that submit returns");
  // A tick can wake while a state report is still inside VHF: its timer was signalled before
  // another thread sent a report the tick had left owed. It finds no read pending and parks,
  // though the reader is there. An update queued then must not leave on that report's readiness
  // callback, a fraction of a millisecond behind it: the callback resumes the worker and the
  // update waits for its tick.
  clock_us=10158100;arms=0;sc26_keepalive_tick(&p);
  check(p.sc26_timer_parked && !s.sc26_report_owed && submitted==6 && arms==0,"an early tick behind a state report in flight parks the worker and owes nothing");
  clock_us=10158300;
  check(!queue(41,report_kind::transition,state_id) && submitted==6,"an update queued meanwhile waits for VHF's read");
  clock_us=10158500;timer_due=0;evt_vhf_ready_for_next_report(&s);
  check(submitted==6 && s.pump.ready() && !p.sc26_timer_parked && arms==1 && timer_due==-36000,
        "the readiness callback resumes the parked worker and leaves the update for its tick");
  clock_us=10162100;sc26_keepalive_tick(&p);
  check(submitted==7 && last_submitted_id==state_id && first_int(s.pump.in_flight_)==41 && s.sc26.last_report_us==10162100
        && !s.sc26_report_owed && !p.sc26_timer_parked,
        "which sends it a tick after the state report, not right behind it");
  // A worker parked by a tick that was due (the reader really was away) left the report owed,
  // and the reader's return still sends it at once.
  clock_us=10166200;sc26_keepalive_tick(&p);
  check(p.sc26_timer_parked && s.sc26_report_owed && !queue(43,report_kind::transition,state_id) && submitted==7,
        "a due tick without a reader parks the worker with the state report owed");
  clock_us=10170000;arms=0;timer_due=0;evt_vhf_ready_for_next_report(&s);
  check(submitted==8 && first_int(s.pump.in_flight_)==43 && !s.sc26_report_owed && s.sc26.last_report_us==10170000,
        "the reader's return sends the owed report at once");
  check(!p.sc26_timer_parked && arms==1 && timer_due==-40000,"and arms the worker once, a full tick after it");
  // A slot the callback does not resume the worker for (no input state yet) is not held by it.
  s.have_last_input=false;p.sc26_timer_parked=true;
  {int early=44;check(s.pump.enqueue(&early,sizeof(early),state_id,report_kind::continuous),"a report queued on a slot without an input state");}
  clock_us=10171000;evt_vhf_ready_for_next_report(&s);
  check(submitted==9 && first_int(s.pump.in_flight_)==44,"is sent at once: nothing would resume the worker for it");
  s.have_last_input=true;p.sc26_timer_parked=false;}
 {// The last MOVE before a lift. A pad MOVE waits for the tick as the continuous snapshot, and
  // the lift, a transition, would supersede it when it arrives before that tick: the end of a
  // swipe never reached Steam. The touch path as written queues the MOVE ahead of the lift.
  using lvg::driver::report_kind; using lvg::touch_event; const UCHAR state_id=lvg::driver::k_sc26_input_report_id;
  device_context t; auto& s=t.controllers[0]; t.controllers[1].state=slot_state::empty;
  // submit_profile_report's Steam Controller branch: encode the state as it is, queue it, submit what may be taken.
  profile_report=[&](controller_slot& slot,report_kind kind){
   lock_context(&t);const int report=lvg::driver::encode_sc26_input(slot.last_input,&slot.sc26);VHFHANDLE vhf=nullptr;
   const auto st=pump_report_locked(&t,slot,&report,sizeof(report),state_id,kind,&vhf);unlock_context(&t);
   return NT_SUCCESS(st)&&vhf!=nullptr?submit_taken(&t,slot,vhf):st;};
  auto touch=[&](uint64_t at,touch_event event,int position){clock_us=at;lvg::touch_state_request r{0,(std::uint8_t)event,position};return NT_SUCCESS(submit_touch_state(&t,nullptr,r));};
  // A tick, and VHF asking for the next report after the one it sent.
  auto tick=[&](uint64_t at){clock_us=at;sc26_keepalive_tick(&t);evt_vhf_ready_for_next_report(&s);};
  auto sent=[&](int count,int value,uint64_t at){return submitted==count && last_submitted_id==state_id && (int)s.pump.in_flight_.data[0]==value && s.sc26.last_report_us==at;};
  const uint64_t b=20000000;s.pump.set_ready();clock_us=b;s.sc26.last_report_us=b;s.sc26.last_battery_us=b;submitted=0;
  check(touch(b+200,touch_event::down,70) && submitted==0 && s.pump.ordered_count==1,"a pad touch waits for the tick");
  tick(b+4000);check(sent(1,70,b+4000),"and leaves on it");
  check(touch(b+5000,touch_event::move,77) && submitted==1 && s.pump.have_latest && s.pump.ordered_count==0,"a MOVE waits for the tick as the latest snapshot");
  check(touch(b+6000,touch_event::up,0) && submitted==1 && s.pump.ordered_count==2 && !s.pump.have_latest,
        "an UP inside the same tick interval queues the waiting MOVE ahead of itself");
  tick(b+8000);check(sent(2,77,b+8000) && s.pump.ordered_count==1,"MOVE then UP inside one tick interval: the MOVE leaves first");
  tick(b+12000);check(sent(3,42,b+12000) && s.pump.ordered_count==0,"and the UP on the following tick");
  tick(b+16000);check(sent(4,42,b+16000),"then the lifted state repeats on the cadence");
  // The MOVE already left on its tick: nothing is waiting, nothing is promoted.
  std::ignore=touch(b+16200,touch_event::down,80);tick(b+20000);
  std::ignore=touch(b+21000,touch_event::move,81);tick(b+24000);
  check(sent(6,81,b+24000) && !s.pump.have_latest,"a MOVE that met its tick has left");
  check(touch(b+25000,touch_event::up,0) && submitted==6 && s.pump.ordered_count==1 && !s.pump.have_latest,"an UP with no MOVE waiting queues only itself");
  tick(b+28000);check(sent(7,42,b+28000) && s.pump.ordered_count==0,"and is the next report");
  // The other lifts keep the MOVE too.
  std::ignore=touch(b+28200,touch_event::down,82);tick(b+32000);std::ignore=touch(b+33000,touch_event::move,83);
  check(touch(b+34000,touch_event::cancel,0) && s.pump.ordered_count==2,"a cancelled contact keeps its last MOVE");
  tick(b+36000);check(sent(9,83,b+36000),"which leaves first");tick(b+40000);
  std::ignore=touch(b+40200,touch_event::down,84);tick(b+44000);std::ignore=touch(b+45000,touch_event::move,85);
  check(touch(b+46000,touch_event::cancel_all,0) && s.pump.ordered_count==2,"cancelling every contact keeps the last MOVE");
  tick(b+48000);check(sent(12,85,b+48000),"which leaves first too");tick(b+52000);
  check(submitted==13 && s.pump.ordered_count==0,"and the cancel follows");
  // Only a lift promotes: a touch DOWN carries the whole state itself.
  clock_us=b+53000;std::ignore=profile_report(s,report_kind::continuous);
  check(s.pump.have_latest && touch(b+53500,touch_event::down,86) && s.pump.ordered_count==1 && !s.pump.have_latest,"a touch DOWN still supersedes a waiting snapshot");
  tick(b+56000);check(sent(14,86,b+56000),"and is the next report");
  // A MOVE that waits for VHF's read instead of the tick (nobody reads, a due tick parked the worker) is kept the same way.
  s.pump.ready_=false;clock_us=b+60000;sc26_keepalive_tick(&t);
  check(t.sc26_timer_parked && s.sc26_report_owed && touch(b+61000,touch_event::move,87) && touch(b+62000,touch_event::up,0) && submitted==14 && s.pump.ordered_count==2,
        "without a reader the waiting MOVE is queued ahead of the UP too");
  clock_us=b+64000;evt_vhf_ready_for_next_report(&s);check(sent(15,87,b+64000) && !t.sc26_timer_parked,"the reader's return sends the MOVE");
  evt_vhf_ready_for_next_report(&s);tick(b+68000);check(sent(16,42,b+68000) && s.pump.ordered_count==0,"and the UP follows a tick later");
  // A tap: no MOVE between DOWN and UP. The tick that sends the DOWN queues no snapshot of its own
  // (the edge is its report), so nothing is left for the lift to promote as if it were a MOVE.
  int queued=states_enqueued;
  check(touch(b+68200,touch_event::down,90) && s.pump.ordered_count==1 && states_enqueued==queued+1,"a tap's DOWN waits for the tick");
  tick(b+72000);check(sent(17,90,b+72000) && !s.pump.have_latest && states_enqueued==queued+1,"the tick that sends an edge queues no snapshot of its own");
  check(touch(b+73000,touch_event::up,0) && s.pump.ordered_count==1 && submitted==17,"so the UP of a tap has nothing to promote");
  tick(b+76000);check(sent(18,42,b+76000) && s.pump.ordered_count==0,"a tap is exactly DOWN and UP on consecutive ticks");
  // A MOVE that arrived behind a queued edge is not the tick's snapshot: it stays, and the lift keeps it.
  std::ignore=touch(b+76200,touch_event::down,91);std::ignore=touch(b+77000,touch_event::move,92);queued=states_enqueued;
  tick(b+80000);check(sent(19,91,b+80000) && s.pump.have_latest && (int)s.pump.latest.data[0]==92 && states_enqueued==queued,"a tick that sends an edge leaves a MOVE waiting behind it alone");
  check(touch(b+81000,touch_event::up,0) && s.pump.ordered_count==2,"and the lift queues that MOVE ahead of itself");
  tick(b+84000);check(sent(20,92,b+84000),"the MOVE leaves on the next tick");
  tick(b+88000);check(sent(21,42,b+88000) && s.pump.ordered_count==0,"and the UP on the one after");
  queued=states_enqueued;tick(b+92000);check(sent(22,42,b+92000) && states_enqueued==queued+1,"with no edge queued the tick sends its own snapshot again");
  // Other profiles carry touch inside every report and are left as they were.
  s.selected_profile=(int)lvg::profile::dualsense;s.pump.ready_=false;s.pump.have_latest=false;
  std::ignore=profile_report(s,report_kind::continuous);
  check(s.pump.have_latest && touch(b+93000,touch_event::up,0) && s.pump.ordered_count==1 && !s.pump.have_latest,"another profile's lift supersedes the snapshot as before");
  profile_report=nullptr;}
 c.sc26_keepalive_thread=(void*)1;joining=&c;start_sc26_keepalive(&c);
 check(c.sc26_timer_running,"exiting worker cannot clear replacement worker's running flag");
 {// D14-01: with a running worker a motion sample is folded and carried by the next tick;
  // without one (no timer, or the cadence not started) it is sent immediately.
  device_context m; lvg::motion_state_request req{0}; submitted=0;
  check(NT_SUCCESS(submit_motion_state(&m,nullptr,req)) && submitted==0 && lifetime_locks==0,
        "motion sample with a running keep-alive worker is folded, not submitted");
  m.sc26_timer_running=false;
  check(NT_SUCCESS(submit_motion_state(&m,nullptr,req)) && submitted==1 && lifetime_locks==0,
        "motion sample without a running worker is submitted at once");
  m.sc26_timer_running=true; m.sc26_keepalive_timer=nullptr;
  check(NT_SUCCESS(submit_motion_state(&m,nullptr,req)) && submitted==2 && lifetime_locks==0,
        "motion sample without a keep-alive timer is submitted at once");
  m.controllers[0].selected_profile=(int)lvg::profile::switch_pro; m.sc26_keepalive_timer=(void*)1;
  check(NT_SUCCESS(submit_motion_state(&m,nullptr,req)) && submitted==3,
        "non-SC26 profiles always submit the motion sample");}
 {// D16-02: the client's battery update is queued as an aside only while a reader exists;
  // without one the period is cleared so the first ready tick sends the fresh value.
  device_context b; lvg::battery_state_request req{0}; pumped_asides=0; clock_us=10'000'000;
  b.controllers[0].pump.ready_=true;
  check(NT_SUCCESS(submit_battery_state(&b,nullptr,req)) && pumped_asides==1 && b.controllers[0].sc26.last_battery_us==clock_us,
        "a battery update with a pending read goes out as an aside and restarts the period");
  b.controllers[0].pump.ready_=false;
  check(NT_SUCCESS(submit_battery_state(&b,nullptr,req)) && pumped_asides==1 && b.controllers[0].sc26.last_battery_us==0,
        "a battery update without a reader is not queued and clears the period");
  b.controllers[1].pump.ready_=false; batteries_enqueued=0; b.controllers[0].pump.ready_=true;
  sc26_keepalive_tick(&b);
  check(batteries_enqueued==1,"the first ready tick after a reader-less update carries the battery");
  b.controllers[0].selected_profile=(int)lvg::profile::switch_pro; submitted=0;
  check(NT_SUCCESS(submit_battery_state(&b,nullptr,req)) && submitted==1 && pumped_asides==1,
        "non-SC26 profiles fold battery into a full report");}
 return failures!=0;}
'''
signatures = [
 '[[nodiscard]] bool accepts_vhf_callbacks(const controller_slot &slot) noexcept',
 '[[nodiscard]] bool sc26_holds_state(const device_context *const context, const controller_slot &slot) noexcept',
 'void stamp_sc26_sequence(controller_slot &slot, lvg::driver::report_buffer &report) noexcept',
 'void mark_sc26_report_taken(\n  device_context *const context,\n  controller_slot &slot,\n'
 '  lvg::driver::report_buffer &report,\n  const bool rearm_keepalive) noexcept',
 '[[nodiscard]] VHFHANDLE take_report_locked(\n  device_context *const context,\n  controller_slot &slot,\n'
 '  const bool rearm_keepalive,\n  const bool sc26_state_due) noexcept',
 '[[nodiscard]] NTSTATUS pump_report_locked(\n  device_context *const context,\n  controller_slot &slot,\n'
 '  const void *const data,\n  const ULONG length,\n  const UCHAR report_id,\n  const lvg::driver::report_kind kind,\n'
 '  VHFHANDLE *const out_vhf,\n'
 '  const bool rearm_keepalive = true,\n  const bool sc26_state_due = false) noexcept',
 'NTSTATUS submit_taken(\n  device_context *const context,\n  controller_slot &slot,\n'
 '  VHFHANDLE vhf) noexcept',
 'bool sc26_keepalive_tick(device_context *const context) noexcept',
 'void evt_vhf_ready_for_next_report(PVOID vhf_client_context)',
 'void arm_sc26_keepalive(device_context *const context) noexcept',
 'void start_sc26_keepalive(device_context *const context) noexcept']
# The input path is one branch of a long IOCTL handler and is not compiled here.
# Its one pacing rule is checked on the text: the input state that starts the
# worker takes its report unrestricted (sc26_state_due = start_keepalive), since
# a worker that then fails to start would leave a held report with no sender.
if '--baseline' not in sys.argv and '&vhf, true, start_keepalive);' not in source:
    raise SystemExit('FAIL: the input state that starts the keep-alive worker must send its report at once')
prefix = prefix.replace('// PRODUCTION_TIMING_CONSTANTS', '\n'.join(
    constant(name) for name in ('k_sc26_tick_ms', 'k_sc26_resend_after_us', 'k_sc26_battery_period_us')))
# The touch events are the protocol's own, so the lifts the touch path names cannot drift from it.
touch_events = re.search(r'enum class touch_event : std::uint8_t \{[^}]*\};',
                         (ROOT/'include/libvirtualgamepad/protocol.h').read_text())
if touch_events is None:
    raise ValueError('Protocol touch events not found')
prefix = prefix.replace('// PRODUCTION_TOUCH_EVENTS', touch_events.group(0))
with tempfile.TemporaryDirectory(prefix='sc26-keepalive-') as directory:
    work = pathlib.Path(directory)
    motion = function('[[nodiscard]] NTSTATUS submit_motion_state(\n  device_context *const context,\n'
                      '  const WDFFILEOBJECT owner,\n  const lvg::motion_state_request &request) noexcept')
    motion = motion.replace('slot->selected_profile == lvg::profile::', 'slot->selected_profile == (int)lvg::profile::')
    battery = function('[[nodiscard]] NTSTATUS submit_battery_state(\n  device_context *const context,\n'
                       '  const WDFFILEOBJECT owner,\n  const lvg::battery_state_request &request) noexcept')
    battery = battery.replace('slot->selected_profile == lvg::profile::', 'slot->selected_profile == (int)lvg::profile::')
    touch = function('[[nodiscard]] NTSTATUS submit_touch_state(\n  device_context *const context,\n'
                     '  const WDFFILEOBJECT owner,\n  const lvg::touch_state_request &request) noexcept')
    touch = re.sub(r'slot->selected_profile ([=!]=) lvg::profile::', r'slot->selected_profile \1 (int)lvg::profile::', touch)
    (work/'test.cpp').write_text(prefix+'\n'.join(map(function, signatures))+'\n'+motion+'\n'+battery+'\n'+touch+suffix)
    sanitize = [] if sys.platform == 'win32' else ['-fsanitize=address,undefined']
    subprocess.run(['g++','-std=c++17','-Wall','-Wextra',*sanitize,
                    str(work/'test.cpp'),'-o',str(work/'test')],check=True)
    raise SystemExit(subprocess.run([str(work/'test')]).returncode)
