static void test_reset_complete_local_isolation();
static void test_reset_legacy_held_rows();
static FxCell reset_fx(uint8_t cmd,uint8_t param) { FxCell f;f.cmd=cmd;f.param=param;return f; }
// Production row/render/codec owners: no test-only reset implementation.
struct ResetSong {
  Module m;
  uint8_t order[1] = {0};
  Note notes[4*3] = {}, extra[4*3*3] = {};
  FxCell fx[4*(3*8+1)] = {};
  int8_t pcm[256];
  ResetSong() {
    for (int i=0;i<256;++i) pcm[i]=i%32<16 ? 20 : -20;
    m.channels=3;m.rows=4;m.speed=6;m.order_count=m.pattern_count=1;
    m.instrument_count=3;m.order=order;m.patterns=notes;m.extra_notes=extra;
    m.fx=fx;m.fx_columns=8;m.meta_columns=1;m.macro_count=1;
    for(int c=0;c<3;++c) m.note_columns[c]=4;
    for(int i=0;i<3;++i) {
      Instrument &ins=m.instruments[i];
      ins.data=pcm;ins.length=ins.loop_len=i==1 ? 128 : 256;
      ins.volume=uint8_t(24+i);ins.finetune=int8_t(i-1);ins.transpose=int8_t(i+1);
      ins.tune=37;ins.pan=uint8_t(64+i*64);ins.flags=kInstrumentEnvelope;
      ins.env_attack_ms=10;ins.env_sustain=48;
      if(i==1) ins.flags|=kInstrumentStereo;
      if(i==2) {ins.type=uint8_t(InstrumentType::kSynth);ins.length=ins.loop_len=0;ins.data=nullptr;synth_voice_defaults(&ins,SynthVoice::kBass);}
    }
  }
  Note &note(int row,int c,int nc=0) { return nc ? extra[(row*3+c)*3+nc-1] : notes[row*3+c]; }
  FxCell &cell(int row,int c,int col) { return fx[row*25+c*8+col]; }
  void seed(Player &p) {
    player_start(&p,&m);
    for(int c=0;c<3;++c) for(int nc=0;nc<m.note_columns[c];++nc) {
      CHECK(player_preview(&p,c,25,1+c,48000,nc));
      Channel &v=*player_voice(&p,c,nc);
      v.porta_speed=7;v.tone_speed=6;v.volslide=0x12;v.offset=3;
      v.arpeggio=0x37;v.vib_speed=5;v.vib_depth=4;v.vib_pos=3;v.vib_wave=7;
      v.trem_speed=5;v.trem_depth=4;v.trem_pos=3;v.trem_wave=7;v.trem_offset=8;
      v.accent=.8f;v.slide_k=.2;v.slide_ticks=5;v.slide_rate=.3f;v.synth_glide=.1;
      v.retrig=2;v.cut_tick=4;v.cut_pending=true;v.delay_tick=5;v.delay_pending=true;v.delay_note=32;
      v.glissando=true;v.volume=3;v.finetune=6;v.tune_ratio=2;
      v.base_period+=17;v.period+=23;v.target_period+=45;
      v.pos=7;v.stop_frame=50;v.env_level=.4f;v.env_stage=EnvStage::kDecay;
      v.env_step=.001f;v.synth_age=73;v.synth_env=.37f;v.synth_nenv=.25f;
      v.synth_pitch=.42f;v.synth_venv=.45f;v.synth_pos=.3;
    }
    p.sequencing=true;
    player_set_pan(&p,0,1);player_set_pan(&p,1,-1);player_set_pan(&p,2,.75f);
  }
};
static void reset_voice_defaults(const Module &m,const Channel &v,const Channel &before) {
  CHECK(v.instrument==before.instrument && v.playing==before.playing);
  CHECK(v.pitch_note==before.pitch_note);
  CHECK(v.pos==before.pos && v.stop_frame==before.stop_frame);
  CHECK(v.env_level==before.env_level && v.env_step==before.env_step && v.env_stage==before.env_stage && v.env_fpms==before.env_fpms);
  CHECK(v.synth_age==before.synth_age && v.synth_env==before.synth_env && v.synth_nenv==before.synth_nenv);
  CHECK(v.synth_pitch==before.synth_pitch && v.synth_venv==before.synth_venv && v.synth_pos==before.synth_pos);
  CHECK(memcmp(&v.synth_ladder,&before.synth_ladder,sizeof v.synth_ladder)==0);
  CHECK(memcmp(&v.synth_decim,&before.synth_decim,sizeof v.synth_decim)==0);
  CHECK(memcmp(&v.synth_fixed,&before.synth_fixed,sizeof v.synth_fixed)==0);
  CHECK(memcmp(&v.synth_body,&before.synth_body,sizeof v.synth_body)==0);
  CHECK(memcmp(&v.synth_band,&before.synth_band,sizeof v.synth_band)==0);
  CHECK(v.rng==before.rng && v.synth303_live==before.synth303_live);
  CHECK(v.porta_speed==0 && v.tone_speed==0 && v.volslide==0 && v.offset==0 && v.arpeggio==0);
  CHECK(v.vib_speed==0 && v.vib_depth==0 && v.vib_pos==0 && v.vib_wave==0);
  CHECK(v.trem_speed==0 && v.trem_depth==0 && v.trem_pos==0 && v.trem_wave==0 && v.trem_offset==0);
  CHECK(v.accent==0 && v.slide_k==0 && v.slide_ticks==0 && v.slide_rate==0 && v.synth_glide==0);
  CHECK(v.retrig==0 && v.cut_tick==0 && !v.cut_pending && v.delay_tick==0 && !v.delay_pending && v.delay_note==0 && !v.glissando);
  const Instrument &ins=m.instruments[v.instrument-1];
  CHECK(v.volume==ins.volume && v.finetune==ins.finetune && v.tune_ratio==instrument_tune_ratio(ins));
  const double pitch=period_for(25+ins.transpose,ins.finetune);
  CHECK(v.base_period==pitch && v.period==pitch && v.target_period==pitch);
  CHECK(v.synth_step==v.step && v.step>0 && std::isfinite(v.step));
}
static void test_reset_placements_and_scopes() {
  printf("RST: both scopes in every note/FX slot, complete mask, continuity and isolation\n");
  for(int operand : {0,10}) for(int placement=0;placement<12;++placement) {
    ResetSong f;Player p,control;f.seed(p);control=p;
    f.m.hidden_channels=4;p.muted[2]=control.muted[2]=true;
    const uint64_t epoch=p.pan_epoch,serial=p.reset_serial;
    // Reset on the final track: earlier tracks must be selected before row processing.
    if(placement<4) f.note(0,2,placement)=poly_note(0,0,kFxResetTrack,uint8_t(operand));
    else f.cell(0,2,placement-4)=reset_fx(kFxplResetTrack,uint8_t(operand));
    Player before=p;
    player_row(&p,48000);
    CHECK(p.reset_mask==(operand==10 ? 7 : 4));CHECK(p.reset_serial==serial+1);CHECK(p.pan_epoch==epoch);
    for(int c=0;c<3;++c) for(int nc=0;nc<4;++nc) {
      if(operand==10 || c==2) reset_voice_defaults(f.m,*player_voice(&p,c,nc),*player_voice(&before,c,nc));
    }
    // A reset-free row is the negative control for all normal row side effects.
    if(placement<4) f.note(0,2,placement)=Note();else f.cell(0,2,placement-4)=FxCell();
    player_row(&control,48000);
    if(!operand) for(int c=0;c<2;++c) for(int nc=0;nc<4;++nc)
      CHECK(memcmp(player_voice(&p,c,nc),player_voice(&control,c,nc),sizeof(Channel))==0);
    CHECK(p.pan[2]==pan_from_byte(f.m.instruments[2].pan) && !p.pan_held[2]);
  }
  ResetSong f;Player p;f.seed(p);
  f.m.mix[kMixrPanAt]=32;f.note(0,2,3)=poly_note(0,0,kFxResetTrack,10);
  f.note(0,0)=poly_note(32,2,8,255);f.note(0,1,2)=poly_note(0,0,kFxResetTrack,0);
  f.cell(0,0,7)=reset_fx(kFxplResetTrack,0);f.cell(0,2,0)=reset_fx(kFxplResetTrack,10);
  const uint64_t serial=p.reset_serial;
  player_row(&p,48000);
  CHECK(p.reset_serial==serial+1 && p.reset_mask==7);
  CHECK(p.channels[0].pitch_note==32 && p.channels[0].instrument==2 && p.channels[0].volume==f.m.instruments[1].volume);
  CHECK(p.pan[0]==1 && p.pan_held[0]); // the late all-track reset preceded this override
  // No implicit reset on a following ordinary row, or at a cycle boundary.
  p.channels[0].porta_speed=9;p.row=1;player_row(&p,48000);
  CHECK(p.channels[0].porta_speed==9 && p.reset_serial==serial+1 && p.reset_mask==0);
  p.row=0;f.note(0,2,3)=Note();f.note(0,1,2)=Note();f.cell(0,0,7)=FxCell();f.cell(0,2,0)=FxCell();
  player_row(&p,48000);CHECK(p.channels[0].porta_speed==9 && p.reset_serial==serial+1);
}
static void test_reset_operands_and_codec() {
  printf("RST: sparse operands, truthful registry/help, byte-preserving codec and critical EFXS\n");
  for(int v=0;v<256;++v) {
    ResetSong f;Player p,control;f.seed(p);control=p;
    f.note(0,0)=poly_note(0,0,kFxResetTrack,uint8_t(v));
    f.note(0,1,3)=poly_note(0,0,kFxResetTrack,uint8_t(v));
    f.cell(0,2,7)=reset_fx(kFxplResetTrack,uint8_t(v));
    player_row(&p,48000);
    const bool valid=v==0 || v==10;
    CHECK((p.reset_serial==1)==valid);CHECK(p.reset_mask==(valid ? 7 : 0));
    if(!valid) {
      // Compare to an ignored opcode, not ARP 00 (which clears its memory).
      f.note(0,0)=f.note(0,1,3)=poly_note(0,0,0x14,0);f.cell(0,2,7)=reset_fx(0x33,0);player_row(&control,48000);
      CHECK(memcmp(p.channels,control.channels,sizeof p.channels)==0);
      CHECK(memcmp(p.extra_channels,control.extra_channels,sizeof p.extra_channels)==0);
      f.note(0,0)=poly_note(0,0,kFxResetTrack,uint8_t(v));f.note(0,1,3)=f.note(0,0);f.cell(0,2,7)=reset_fx(kFxplResetTrack,uint8_t(v));
    }
    uint8_t bytes[8192];size_t size=0;const bool saved=module_save(&f.m,bytes,sizeof bytes,&size);CHECK(saved);
    if(!saved) continue;
    Module loaded;const bool loaded_ok=module_load(&loaded,bytes,size);CHECK(loaded_ok);
    if(!loaded_ok) continue;
    CHECK(module_note(&loaded,0,0,0)->param==v && module_note(&loaded,0,0,1,3)->param==v);
    CHECK(loaded.fx[2*8+7].cmd==kFxplResetTrack && loaded.fx[2*8+7].param==v);
    for(auto lane : {mix::Lane::NoteEffect,mix::Lane::PlaneChannel}) {
      mix::CommandInfo ci;CHECK(mix::command_lookup(lane,lane==mix::Lane::NoteEffect ? kFxResetTrack : kFxplResetTrack,nullptr,&ci));
      CHECK(ci.shape==ParamShape::Choice && ci.choice_count==2);
      char text[160];mix::command_value_text(&ci,uint8_t(v),text,sizeof text);
      CHECK(strcmp(text,v==0 ? "Containing track" : v==10 ? "All tracks" : "Invalid operand, ignored")==0);
    }
    char repr[8];note_fx_repr(kFxResetTrack,uint8_t(v),repr,sizeof repr);
    char expected[8];snprintf(expected,sizeof expected,"R%02X",v);CHECK(strcmp(repr,expected)==0);
  }
  // FX-only songs need EFXS too: it is critical and names 13, which the old
  // EFXS-aware reader (maximum 12) must refuse before reading the optional FXPL.
  ResetSong f;f.m.extra_notes=nullptr;for(int c=0;c<3;++c)f.m.note_columns[c]=1;
  f.cell(0,2,7)=reset_fx(kFxplResetTrack,10);uint8_t bytes[8192];size_t size=0;
  CHECK(module_save(&f.m,bytes,sizeof bytes,&size));
  const size_t directory=32+1+3*32+4*3*4+2*256;
  bool found=false;
  for(int b=0;b<read_u16(bytes+26);++b) {
    const uint8_t *entry=bytes+directory+b*kDirectoryEntryBytes;
    if(read_u16(entry)==kBlockEfxs) {
      found=true;CHECK(read_u16(entry+2)==kBlockCritical);CHECK(read_u32(entry+8)==2);
      const uint8_t *payload=bytes+read_u32(entry+4);
      CHECK(payload[0]==0x13 && payload[1]==0);CHECK(payload[0]>0x12);
    }
  }
  CHECK(found);
  mix::CommandInfo ci;CHECK(!mix::command_lookup(mix::Lane::PlaneMeta,kFxplResetTrack,nullptr,&ci));
  // A 32 in meta is no reset, regardless of its byte; it is not a macro index.
  f.m.fx=f.fx;f.fx[3*8]=reset_fx(kFxplResetTrack,10);f.cell(0,2,7)=FxCell();
  Player p;f.seed(p);player_row(&p,48000);CHECK(p.reset_serial==0 && p.reset_mask==0);
}
static void test_reset_pitch_paths_and_ticks() {
  printf("RST: authored pitch targets, delay trigger, zero recall, speeds and held ticks\n");
  for(int mode=0;mode<5;++mode) {
    ResetSong f;Player p;f.seed(p);
    // Instrument only, strike, ED2 delay, tied destination, tone porta destination.
    f.note(0,0)=poly_note(mode==0 ? 0 : 32,mode==0 ? 2 : 0,mode==2 ? 0xE : mode==4 ? 3 : 0,mode==2 ? 0xD2 : 0);
    if(mode==3) f.cell(0,0,0)=reset_fx(kFxplSlide,6);
    p.channels[0].delay_pending=false;player_row(&p,48000);
    CHECK(p.channels[0].pitch_note==(mode==0 || mode==2 ? 25 : 32));
    if(mode==2) {p.tick=2;player_effects(&p,48000);CHECK(p.channels[0].pitch_note==32);}
    p.row=1;f.note(1,0)=poly_note(0,0,kFxResetTrack,0);player_row(&p,48000);
    const Channel &v=p.channels[0];const Instrument &ins=f.m.instruments[v.instrument-1];
    CHECK(v.period==period_for((mode==0 ? 25 : 32)+ins.transpose,ins.finetune));
    CHECK(v.period==v.base_period && v.period==v.target_period && v.synth_step==v.step);
    CHECK(v.tone_speed==0 && !v.delay_pending && v.delay_note==0 && v.slide_ticks==0);
  }
  for(int speed : {1,6}) {
    ResetSong f;f.m.speed=speed;Player p;f.seed(p);
    f.note(0,0)=poly_note(0,0,kFxResetTrack,0);
    f.note(0,0,1)=poly_note(0,0,1,0); // zero recalls cleared memory, never the old 7
    f.note(0,1)=poly_note(0,0,0xE,0xE2); // two extra rows of ticks
    player_tick(&p,48000);const auto serial=p.reset_serial;
    const double pitch=p.extra_channels[0][0].period;
    p.channels[0].porta_speed=11;
    for(int i=0;i<speed*2;++i) player_tick(&p,48000);
    CHECK(p.reset_serial==serial && p.channels[0].porta_speed==11);
    CHECK(p.extra_channels[0][0].period==pitch && p.extra_channels[0][0].porta_speed==0);
  }
  // Idle/no instrument and repeated authored rows are finite and idempotent.
  ResetSong f;f.note(0,0)=poly_note(0,0,kFxResetTrack,10);Player p;player_start(&p,&f.m);
  player_row(&p,48000);const Channel first=p.channels[0];player_row(&p,48000);
  CHECK(memcmp(&first,&p.channels[0],sizeof first)==0);
  CHECK(p.channels[0].volume==0 && p.channels[0].finetune==0 && p.channels[0].tune_ratio==1);
  CHECK(p.channels[0].period==0 && p.channels[0].step==0 && !p.channels[0].playing);
}
static void test_reset_mixer_order_and_tails() {
  printf("RST: row event once, same-row overrides, local isolation and tail-safe saved defaults\n");
  for(bool plane : {false,true}) for(bool global : {false,true}) for(bool reversed : {false,true}) {
    ResetSong f;if(!plane) f.m.fx=nullptr;
    mix::config_set_send_level(f.m.mix,0,0,.25f);
    f.m.hidden_channels=4;Player p;f.seed(p);p.muted[2]=true;
    mix::Mixer mx;CHECK(mix::mixer_config_read(&mx,&f.m));mix::fxpl_sync(&mx,&p);
    mx.fxpl_epoch=p.pan_epoch;mx.fxpl_seen=p.ticks_elapsed;
    mx.master_gain=.91f;mx.channel_volume[0]=.63f;mx.channel_output[0]=1;
    mix::slot_set_kind(&mx.insert[0],mix::FxKind::kFilter);mx.insert[0].param[1]=.3f;mix::slot_hold(&mx.insert[0]);mx.insert[0].param[1]=.8f;
    mix::slot_set_kind(&mx.send[0],mix::FxKind::kDelay);mx.send[0].param[1]=.77f;
    // Real delay buffers and their cursors must survive parameter reversion.
    mx.insert[0].svf[0].ic1=.37f;
    float tail[128]={};CHECK(fx::delay_init(&mx.send[0].delay,tail,sizeof tail,48000,0.001f));
    mx.send[0].delay.buffer[0]=.42f;mx.send[0].delay.write=9;
    mx.fxpl_filter[0]=true;mx.fxpl_type[0]=3;mx.fxpl_val[0][mix::kFxplCutoff]=17;
    mx.send_level[0][0]=.9f;mx.fxpl_mem[0][mix::kFxplSendSet]=99;
    mx.fxpl_mem[1][mix::kFxplSendSet]=71;
    if(global) f.note(0,2,3)=poly_note(0,0,kFxResetTrack,10);
    else f.note(0,0,3)=poly_note(0,0,kFxResetTrack,0);
    // Primary pan/new note are owned by the player; mixer reset must not erase them.
    f.note(0,0)=poly_note(32,2,8,255);
    if(plane) {
      const int a=reversed ? 7 : 0,b=reversed ? 0 : 7;
      f.cell(0,0,a)=reset_fx(kFxplResetTrack,0);f.cell(0,0,b)=reset_fx(mix::kFxplSendSet,0);
      f.cell(0,0,3)=reset_fx(uint8_t(mix::kFxplSlotSet+mix::kSlotInsert*8+1),51);
    }
    const auto epoch=p.pan_epoch;
    player_tick(&p,48000);mix::fxpl_run(&mx,&p,0,0,0);
    CHECK(p.pan[0]==1 && p.channels[0].pitch_note==32 && p.pan_epoch==epoch);
    CHECK(mx.master_gain==.91f && mx.channel_volume[0]==.63f && mx.channel_output[0]==1);
    CHECK(mx.fxpl_val[0][mix::kFxplGain]==.91f*128 && !mx.fxpl_filter[0] && mx.fxpl_type[0]==0);
    CHECK(mx.fxpl_val[0][mix::kFxplCutoff]==255 && mx.fxpl_val[0][mix::kFxplRes]==0);
    CHECK(mx.fxpl_mem[0][mix::kFxplSendSet]==0);
    CHECK(mx.fxpl_mem[1][mix::kFxplSendSet]==(global ? 0 : 71));
    CHECK(mx.send_level[0][0]==(plane ? 0.f : mix::config_send_level(f.m.mix,0,0)));
    CHECK(fabsf(mx.insert[0].param[1]-(plane ? .2f : .3f))<1e-7f);
    CHECK(mx.insert[0].svf[0].ic1==.37f);
    CHECK(mx.send[0].param[1]==.77f && mx.send[0].delay.buffer[0]==.42f && mx.send[0].delay.write==9);
    CHECK(p.speed==6 && p.bpm==125 && p.order==0 && p.row==0 && p.tick==1);
    // Repeated callback within a tick and later ticks never consume it again.
    mx.insert[0].param[1]=.6f;mx.send_level[0][0]=.7f;
    mix::fxpl_run(&mx,&p,0,0,0);CHECK(mx.insert[0].param[1]==.6f && mx.send_level[0][0]==.7f);
    player_tick(&p,48000);mix::fxpl_run(&mx,&p,0,0,1);
    CHECK(mx.insert[0].param[1]==.6f && mx.send_level[0][0]==.7f);
    float ringing[1]={};mix::slot_process_mono(&mx.insert[0],ringing,1,48000);
    CHECK(ringing[0]!=0 && std::isfinite(ringing[0]));
    float dl[64]={},dr[64]={};fx::delay_set(&mx.send[0].delay,.001f,0,0,1,false);
    fx::delay_process(&mx.send[0].delay,dl,dr,64);
    float energy=0;for(int i=0;i<64;++i)energy+=fabsf(dl[i])+fabsf(dr[i]);
    CHECK(energy>0); // the retained buffered send tail is still rendered
  }
}
static void test_reset_render_and_seek() {
  printf("RST: sustained PCM/stereo/synth through real render, skip and seek owners\n");
  ResetSong f;f.m.speed=1;
  for(int c=0;c<3;++c) for(int nc=0;nc<4;++nc)
    f.note(0,c,nc)=poly_note(25,uint8_t(c+1),0,0);
  f.note(1,2,3)=poly_note(0,0,kFxResetTrack,10);
  Player p;player_start(&p,&f.m);mix::Mixer mx;CHECK(mix::mixer_config_read(&mx,&f.m));
  double audio[512]={};
  for(int left=960;left>0;) {int n=left>256?256:left;mix::mixer_render_add(&mx,&p,audio,n,2,48000);left-=n;}
  Player before=p;const auto epoch=p.pan_epoch;
  mx.voice_filter[0].ic1=.77f;
  mix::mixer_render_add(&mx,&p,audio,1,2,48000);
  CHECK(p.reset_serial==1 && p.pan_epoch==epoch && p.reset_mask==7);
  CHECK(mx.voice_filter[0].ic1==.77f);
  for(int c=0;c<3;++c) for(int nc=0;nc<4;++nc) {
    const Channel &v=*player_voice(&p,c,nc),&b=*player_voice(&before,c,nc);
    CHECK(v.playing && v.instrument==b.instrument && v.env_level>0);
    CHECK(v.env_level>=b.env_level && v.env_level-b.env_level<.01f);
    if(c==2) CHECK(v.synth_age==b.synth_age+1);
    else CHECK(v.pos>0 && fabs(v.pos-b.pos-v.step)<1e-9);
  }
  // Plain renderer and frame-skipping share the same sequencing/anchor owner.
  Player plain,skip;player_start(&plain,&f.m);player_start(&skip,&f.m);
  for(int left=961;left>0;) {int n=left>256?256:left;render_add(&plain,audio,n,2,48000);player_skip(&skip,48000,n);left-=n;}
  CHECK(plain.reset_serial==1 && skip.reset_serial==1);
  CHECK(plain.channels[0].period==skip.channels[0].period && plain.channels[0].pos==skip.channels[0].pos);
  CHECK(player_seek(&p,0,1));const auto serial=p.reset_serial;
  mix::mixer_render_add(&mx,&p,audio,1,2,48000);CHECK(p.reset_serial==serial+1 && mx.reset_seen==p.reset_serial);
}
static void test_reset_interactive_runtime() {
  ntrk_test::InteractiveFixture f(2,1);
  f.notes[0].effect=1;f.notes[0].param=7;
  f.notes[3]=poly_note(0,0,kFxResetTrack,10);
  f.fx[1*3+1]=reset_fx(kFxplResetTrack,0);
  CHECK(imus_plane_command(kFxplResetTrack) && !imus_plane_command(0x33));
  interactive::RuntimeBinding binding;
  CHECK(binding.compile(f.module,1,f.caps,3)==interactive::Status::Ok);
  Player p;mix::Mixer mx;interactive::Runtime runtime;
  CHECK(runtime.bind(binding,p,mx,1,48000)==interactive::Status::Ok);
  double audio[2048]={};runtime.render(audio,961,2,48000);
  CHECK(p.reset_serial==1 && p.reset_mask==3 && p.channels[0].porta_speed==0 && mx.reset_seen==p.reset_serial);
}
static void test_reset_macro_order() {
  ResetSong f;Player p;f.seed(p);
  f.note(0,2,3)=poly_note(0,0,kFxResetTrack,10);
  f.m.macro_count=1;f.m.macros[0].target_count=1;
  MacroTarget &target=f.m.macros[0].targets[0];
  target.target=mix::kFxplSend;target.scope=0;target.scale=256;
  f.fx[24]=reset_fx(1,128);f.cell(0,0,0)=reset_fx(mix::kFxplSendSet,192);
  mix::Mixer mx;mix::fxpl_sync(&mx,&p);mx.fxpl_epoch=p.pan_epoch;
  mix::mixer_set_macro(&mx,1,220);
  player_tick(&p,48000);mix::fxpl_run(&mx,&p,0,0,0);
  CHECK(fabsf(mx.send_level[0][0]-220.f/255)<1e-7f && mx.macro_pending==0);
  // Without the later plane and host override, meta still lands after reset.
  p.row=0;p.tick=0;f.cell(0,0,0)=FxCell();
  player_tick(&p,48000);mix::fxpl_run(&mx,&p,0,0,0);
  CHECK(fabsf(mx.send_level[0][0]-128.f/255)<1e-7f);
}
static void test_reset_track_state() {
  test_reset_placements_and_scopes();test_reset_operands_and_codec();
  test_reset_pitch_paths_and_ticks();test_reset_mixer_order_and_tails();
  test_reset_render_and_seek();test_reset_interactive_runtime();test_reset_macro_order();test_reset_legacy_held_rows();test_reset_complete_local_isolation();
}

static void test_reset_legacy_held_rows() {
  printf("RST guard preserves independently fixed legacy EEx note and FX timing\n");
  for(int speed : {1,6}) for(int encoding : {-1,0,1}) {
    ResetSong f;f.m.speed=speed;f.m.rows=1;
    f.note(0,0)=poly_note(25,1,0xE,0xE2);
    if(encoding==0) f.note(0,0,1)=poly_note(0,0,kFxResetTrack,0);
    if(encoding==1) f.cell(0,0,7)=reset_fx(kFxplResetTrack,0);
    f.cell(0,1,0)=reset_fx(mix::kFxplPanSet,192);
    Player p;player_start(&p,&f.m);mix::Mixer mx;mix::mixer_config_read(&mx,&f.m);
    for(int i=1;i<=18;++i) {
      p.channels[0].pos=123;
      const int tick=p.tick;
      player_tick(&p,48000);mix::fxpl_run(&mx,&p,0,0,tick);
      CHECK(p.row==0 && p.order==0 && p.ticks_elapsed==uint64_t(i));
      CHECK(p.tick==(speed==1 ? 0 : i<6 ? i : i<18 ? 5 : 0));
      CHECK(p.extra_ticks==(speed==1 ? 1 : i<6 ? 12 : i<18 ? 17-i : 0));
      CHECK(p.channels[0].pos==(speed==1 || i==1 ? 0 : 123));
      CHECK(p.pan[1]==pan_from_byte(192));
      CHECK(p.reset_serial==uint64_t(encoding<0 ? 0 : 1));
      if(i>1 && encoding>=0) CHECK(p.channels[0].porta_speed==29);
      if(encoding>=0) p.channels[0].porta_speed=29;
    }
    if(speed==6 && encoding>=0) {
      player_tick(&p,48000);CHECK(p.reset_serial==2); // actual next authored row
    }
  }
}

static void reset_capture_svf(std::vector<double>& out,const fx::Svf& f) {
  out.insert(out.end(),{f.ic1,f.ic2,f.a1,f.a2,f.a3,f.k});
}
static void reset_capture_slot(std::vector<double>& out,const mix::Slot& s) {
  out.push_back(int(s.kind));
  for(int i=0;i<8;++i) {out.push_back(s.param[i]);out.push_back(s.base[i]);out.push_back(s.applied[i]);}
  out.insert(out.end(),{double(s.applied_kind),s.applied_rate,s.beat_seconds,s.applied_beat,
    s.lim_pre,s.lim_ceil,s.lim_step,s.lim_gain});
  for(int i=0;i<2;++i) reset_capture_svf(out,s.svf[i]);
  if(s.kind==mix::FxKind::kDelay) {
    const fx::Delay& d=s.delay;
    out.insert(out.end(),{double(d.capacity),double(d.write),d.rate,d.time_target,d.time_cur,d.glide,
      d.feedback,d.damping,d.mix,double(d.ping_pong),double(d.snap),d.lp_left,d.lp_right});
    for(int i=0;i<d.capacity*2;++i)out.push_back(d.buffer[i]);
  }
}
static std::vector<double> reset_unaffected_state(const Player& p,const mix::Mixer& mx,int track) {
  std::vector<double> out;
  out.insert(out.end(),{p.pan[track],double(p.pan_held[track]),mx.channel_volume[track],
    double(mx.channel_pan[track]),double(mx.channel_output[track]),mx.master_gain,mx.width,
    double(mx.fxpl_type[track]),double(mx.fxpl_filter[track]),double(mx.fxpl_seen),
    double(mx.fxpl_epoch),double(mx.fxpl_synced),double(mx.strip_seen),double(mx.strip_pan_dirty)});
  for(int i=0;i<mix::kFxplValues;++i)out.push_back(mx.fxpl_val[track][i]);
  for(int i=0;i<mix::kFxplCmdCount;++i)out.push_back(mx.fxpl_mem[track][i]);
  for(int i=0;i<kMaxFxColumns;++i) {out.push_back(mx.fxpl_cmd[track][i]);out.push_back(mx.fxpl_param[track][i]);}
  for(int i=0;i<kMaxMetaColumns;++i) {out.push_back(mx.fxpl_meta_cmd[i]);out.push_back(mx.fxpl_meta_param[i]);}
  for(int i=0;i<kMaxMacros;++i)out.push_back(mx.macro_in[i]);
  out.push_back(mx.macro_pending);
  for(int s=0;s<mix::kSends;++s) {
    out.push_back(mx.send_level[track][s]);out.push_back(mx.send_output[s]);out.push_back(int(mx.send_mode[s]));
    reset_capture_slot(out,mx.send[s]);
  }
  for(int i=0;i<kMixrSlots;++i){out.push_back(mx.return_level[i]);out.push_back(mx.slot_peak[i]);}
  for(int i=0;i<kMixrMasterSlots;++i)reset_capture_slot(out,mx.master_fx[i]);
  reset_capture_slot(out,mx.insert[track]);
  for(int nc=0;nc<p.module->note_columns[track];++nc) {
    const int vi=nc ? kMaxChannels+track*3+nc-1 : track;
    reset_capture_svf(out,mx.voice_filter[vi]);reset_capture_svf(out,mx.voice_filter_r[vi]);
    out.push_back(mx.voice_pos[vi]);out.push_back(mx.voice_age[vi]);
    const Channel& c=nc ? p.extra_channels[track][nc-1] : p.channels[track];
    out.insert(out.end(),{double(c.instrument),c.tune_ratio,c.period,c.base_period,c.target_period,
      double(c.pitch_note),c.volume,c.pos,double(c.stop_frame),c.step,double(c.playing),
      c.env_level,c.env_step,c.env_fpms,double(c.env_stage),double(c.porta_speed),double(c.tone_speed),
      double(c.volslide),double(c.offset),double(c.arpeggio),double(c.vib_speed),double(c.vib_depth),
      double(c.vib_pos),double(c.vib_wave),double(c.trem_speed),double(c.trem_depth),double(c.trem_pos),
      double(c.trem_wave),c.trem_offset,double(c.rng),double(c.finetune),double(c.glissando),c.accent,
      c.slide_k,double(c.slide_ticks),c.slide_rate,c.synth_glide,double(c.retrig),double(c.cut_tick),
      double(c.cut_pending),double(c.delay_tick),double(c.delay_pending),double(c.delay_note)});
  }
  return out;
}
static void test_reset_complete_local_isolation() {
  printf("RST local isolation: independent full strip/filter/delay state and real stereo audio controls\n");
  ResetSong song[2];Player player[2];mix::Mixer mixer[2];float delay[2][2][512]={};
  for(int side=0;side<2;++side) {
    ResetSong& f=song[side];Player& p=player[side];mix::Mixer& mx=mixer[side];
    f.m.rows=2;f.seed(p);p.muted[0]=p.muted[2]=true;
    for(int c=0;c<3;++c)for(int nc=0;nc<4;++nc)player_voice(&p,c,nc)->stop_frame=0;
    if(side==0)f.note(1,0,3)=poly_note(0,0,kFxResetTrack,0);
    // Affected track is muted only at the output: its voices and commands still
    // advance. The audible track and its bus tails are the independent control.
    f.cell(0,1,0)=reset_fx(mix::kFxplCutoffSet,140);f.cell(0,1,1)=reset_fx(mix::kFxplResSet,150);
    f.cell(0,1,2)=reset_fx(mix::kFxplTypeSet,1);f.cell(0,1,3)=reset_fx(mix::kFxplPanSet,160);
    f.cell(0,1,4)=reset_fx(mix::kFxplSendSet,128);f.cell(0,1,5)=reset_fx(mix::kFxplSendSet+1,96);
    f.cell(1,1,0)=reset_fx(mix::kFxplCutoffSlide,2);f.cell(1,1,1)=reset_fx(mix::kFxplPanSlide,1);
    f.cell(1,1,2)=reset_fx(mix::kFxplSendSlide,uint8_t(-2));
    f.cell(1,1,3)=reset_fx(mix::kFxplSlotSlide+mix::kSlotInsert*8+1,1);
    CHECK(mix::mixer_config_read(&mx,&f.m));
    mx.channel_volume[1]=.7f;mx.master_gain=.81f;mx.width=.8f;
    mx.insert[1].param[1]=.4f;mx.insert[1].param[2]=.6f;mix::slot_set_kind(&mx.insert[1],mix::FxKind::kFilter);
    for(int s=0;s<2;++s) {
      CHECK(fx::delay_init(&mx.send[s].delay,delay[side][s],sizeof delay[side][s],48000,.004f));
      mx.send[s].param[0]=.00075f;mx.send[s].param[1]=.35f;mx.send[s].param[3]=.6f;
      mix::slot_set_kind(&mx.send[s],mix::FxKind::kDelay);
    }
    double out[512]={};for(int n=0;n<5760;n+=240)mix::mixer_render_add(&mx,&p,out,240,2,48000);
    mx.fxpl_mem[0][mix::kFxplSendSet]=77;mx.fxpl_filter[0]=true;
    mx.send_level[0][0]=.9f;p.channels[0].porta_speed=29;p.channels[0].volume=3;
  }
  CHECK(mixer[0].send[0].delay.buffer!=mixer[1].send[0].delay.buffer);
  CHECK(mixer[0].send[1].delay.buffer!=mixer[1].send[1].delay.buffer);
  CHECK(reset_unaffected_state(player[0],mixer[0],1)==reset_unaffected_state(player[1],mixer[1],1));
  double tail=0;for(int i=0;i<mixer[0].send[0].delay.capacity*2;++i)tail+=fabs(delay[0][0][i]);CHECK(tail>0);
  double energy=0;
  for(int frames : {1,37,240,240,240,240}) {
    double a[480]={},b[480]={};
    mix::mixer_render_add(&mixer[0],&player[0],a,frames,2,48000);
    mix::mixer_render_add(&mixer[1],&player[1],b,frames,2,48000);
    for(int i=0;i<frames*2;++i) {CHECK(a[i]==b[i]);energy+=fabs(a[i]);}
    CHECK(reset_unaffected_state(player[0],mixer[0],1)==reset_unaffected_state(player[1],mixer[1],1));
    CHECK(player[0].channels[0].porta_speed==0 && player[1].channels[0].porta_speed==29);
    CHECK(player[0].channels[0].volume==song[0].m.instruments[0].volume && player[1].channels[0].volume==3);
    CHECK(mixer[0].fxpl_mem[0][mix::kFxplSendSet]==0 && mixer[1].fxpl_mem[0][mix::kFxplSendSet]==77);
    CHECK(!mixer[0].fxpl_filter[0] && mixer[1].fxpl_filter[0]);
  }
  CHECK(energy>0 && player[0].channels[1].playing && player[1].channels[1].playing);
}
