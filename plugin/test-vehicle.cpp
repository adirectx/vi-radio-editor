#include "vehicle_ui.cpp"
#include <cassert>
int hooks{},removed{},ticks{},calls{},fail{},tier{};
uintptr_t clearDuring{};
void pass(NativeFrame* frame){
    ++calls;
    if(clearDuring && frame->args[1]==clearDuring+0x78){
        set_row_flags(clearDuring,0);
        clearDuring=0;
    }
}
void text(NativeFrame*f){*f->result=f->args[1];}
void loud(NativeFrame*f){
    float vals[]={.25f,.75f,1.f};
    memcpy(f->result,vals+tier,4);
}
int main(){
    vise_host_api_v1 h{};h.size=sizeof h;h.abi_major=VISE_ABI_MAJOR;h.abi_minor=VISE_ABI_MINOR;
    h.log=[](void*,vise_log_level_t,vise_str_view_t s){printf("%.*s\n",int(s.len),s.data);};
    h.query_capability=[](void*,vise_str_view_t,int32_t* b){*b=1;return VISE_OK;};
    h.register_hook=[](void*,const vise_hook_desc_v1* d,vise_handle_t* result){
        if(fail&&hooks==2)return VISE_ERR_UNAVAILABLE;
        *d->original=reinterpret_cast<void*>(&pass);result->id=++hooks;return VISE_OK;
    };
    h.unregister_hook=[](void*,vise_handle_t){++removed;return VISE_OK;};
    h.target_image=[](void*,vise_target_image_info_v1* i){
        i->base_address=0x10000000;i->image_size=0xb06d000;i->coff_timestamp=kGameTimestamp;return VISE_OK;
    };
    h.register_tick=[](void*,vise_tick_fn,void*,vise_handle_t* out){out->id=1;++ticks;return VISE_OK;};
    h.unregister_tick=[](void*,vise_handle_t){--ticks;return VISE_OK;};
    vise_plugin_info_v1 info{};
    fail=1;assert(vise_plugin_init(&h,&info)==VISE_OK);
    assert(hooks==2&&removed==2&&ticks==0);vise_plugin_shutdown(&h);
    fail=hooks=removed=0;
    assert(vise_plugin_init(&h,&info)==VISE_OK);assert(hooks==4&&ticks==1);
    g_mod.create_text=text;g_mod.radio_loudness=loud;
    alignas(8) unsigned char memory[0x100]{};
    const auto p=(uintptr_t)memory;
    uint64_t args[]={kWheelModel,p}, result{};NativeFrame f{args,&result,2};
    for(int n=2;n<=6;n++){
        args[1]=p;array_cleared_detour(&f);
        for(int i=0;i<n;++i)array_appended_detour(&f);
        safe_write(p+8,n-2);args[1]=p+0x78;
        g_mod.connected=false;g_mod.wheel=Wheel::Car;calls=0;
        field_changed_detour(&f);assert(calls==1&&!memory[0x80]);
        g_mod.connected=true;g_mod.wheel=Wheel::Other;field_changed_detour(&f);assert(!memory[0x80]);
        g_mod.wheel=Wheel::Car;
        const int initial[]={8,0x80,0x81,0x88,0x58};
        args[1]=p+initial[n-2];tier=2;calls=0;field_changed_detour(&f);
        assert(memory[0x80]&&memory[0x81]&&calls==4);
        uint64_t firstLabel{};assert(safe_read(p+0x88,firstLabel)&&firstLabel==kTierLabels[2]);
        g_mod.settle=1;
        args[1]=p+0x58;calls=0;field_changed_detour(&f);
        assert(calls==4&&!g_mod.settle);
        calls=0;field_changed_detour(&f);assert(calls==1);
        memory[0x80]=memory[0x81]=0;calls=0;field_changed_detour(&f);
        assert(calls==4&&memory[0x80]&&memory[0x81]);
        clearDuring=p;
        for(tier=0;tier<3;++tier){
            args[1]=p+0x78;
            calls=0;field_changed_detour(&f);
            assert(memory[0x80]==1&&memory[0x81]==1&&calls==4);
            uint64_t label{};assert(safe_read(p+0x88,label)&&label==kTierLabels[tier]);
            for(int flag : {0x80,0x81}){
                calls=0;memory[flag]=0;args[1]=p+flag;field_changed_detour(&f);
                assert(calls==4&&memory[0x80]&&memory[0x81]);
            }
        }
        args[1]=p+8;safe_write(p+8,n-1);field_changed_detour(&f);
        assert(!memory[0x80]&&!memory[0x81]);
        args[1]=p+0x81;field_changed_detour(&f);
        assert(!memory[0x80]&&!memory[0x81]);
        safe_write(p+8,n-2);args[1]=p+8;tier=1;field_changed_detour(&f);
        assert(memory[0x80]&&memory[0x81]);
        g_mod.wheel=Wheel::Other;memory[0x80]=memory[0x81]=0;
        args[1]=p+0x80;field_changed_detour(&f);assert(!memory[0x80]&&!memory[0x81]);
    }
    assert(g_mod.rows==65&&g_mod.hides==5&&g_mod.repairs==40&&g_mod.late==5);
    vise_plugin_shutdown(&h);assert(removed==4&&ticks==0);
    puts("PASS 5 openings without label, 5 deferred notifications, 40 resets, all tiers, tab returns, disconnection, receiver and rollback");
}
