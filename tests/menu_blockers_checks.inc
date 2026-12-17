#include "../src/mixer_session.hpp"
#include "../src/spotify_selection.hpp"

// No external apps, audio devices or game sessions. Use independent mixer
// objects and a fresh profile so failure paths cannot touch the real files.
static int check_blockers(const fs::path& root) {
    REQUIRE(!fs::exists(root));
    fs::create_directories(root);
    {
        const auto bin=root/L"runner"/L"bin";
        const auto host=bin/L"script-host";
        fs::create_directories(bin);
        put(bin.parent_path()/L"BUILD.txt","LarpCity v1.3.1\n");
        REQUIRE(radio_host_layout(bin.wstring())==RadioHost::standalone);
        put(bin.parent_path()/L"BUILD.txt","\xef\xbb\xbf" "larp-frontier v1\n");
        REQUIRE(radio_host_layout(bin.wstring())==RadioHost::incomplete);
        put(bin.parent_path()/L"BUILD.txt","larp.exe built locally\r\n(larp frontier; local build)\r\n");
        REQUIRE(radio_host_layout(bin.wstring())==RadioHost::incomplete);
        put(bin.parent_path()/L"BUILD.txt","ordinary runner");
        fs::create_directory(host);
        REQUIRE(radio_host_layout(bin.wstring())==RadioHost::incomplete);
        fs::create_directory(host/L"profiles");
        REQUIRE(radio_host_layout(bin.wstring())==RadioHost::incomplete);
        fs::create_directory(host/L"gta6-custom-radio");
        REQUIRE(radio_host_layout(bin.wstring())==RadioHost::integrated);
        const auto other=root/L"other";
        fs::create_directories(other/L"script-host"/L"gta6-custom-radio");
        REQUIRE(radio_host_layout(other.wstring())==RadioHost::incomplete);
        put(other/L"script-host"/L"profiles","not a directory");
        REQUIRE(radio_host_layout(other.wstring())==RadioHost::incomplete);
        std::cout<<"PASS radio startup: standalone, integrated and incomplete Frontier layouts.\n";
    }
    g_dir=root.wstring();
    g_state_path=(root/L"state.ini").wstring();
    const auto ini=root/L"radio.ini";
    const std::string text="; custom\r\nvolume=65\r\ngame_radio_volume=80\r\nstation_name=Untouched\r\n";
    put(ini,text);
    g_cfg=load_config(ini.wstring());
    g_game_vol=g_cfg.game_radio_volume;
    setup_radio_menu();
    const auto volume=fm::menu::field("volume"), builtin=fm::menu::field("game_radio_volume");
    REQUIRE(volume && builtin);
    std::vector<fm::menu::SettingEdit> edits{{volume,"65",volume->def},{builtin,"81",builtin->def}};
    REQUIRE(save_options(edits)==outside_edit);
    REQUIRE(get(ini)==text && g_cfg.volume==65 && g_cfg.game_radio_volume==80);
    REQUIRE(!fs::exists(root/L"radio.ini.before-menu"));
    edits.back().before="80";
    REQUIRE(save_options(edits).empty());
    REQUIRE(get(root/L"radio.ini.before-menu")==text);
    const auto after=load_config(ini.wstring());
    REQUIRE(after.volume==90 && after.game_radio_volume==100 && g_cfg.volume==90 && g_game_vol==100);
    REQUIRE(get(ini).find("station_name=Untouched")!=std::string::npos);

    struct Volume {
        float level;
        BOOL mute;
        bool unreadable=false;
        HRESULT GetMasterVolume(float* out){*out=level;return unreadable?E_FAIL:S_OK;}
        HRESULT GetMute(BOOL* out){*out=mute;return S_OK;}
        HRESULT SetMasterVolume(float value,void*){level=value;return S_OK;}
        HRESULT SetMute(BOOL value,void*){mute=value;return S_OK;}
    } app{.25f,TRUE}, web{.58f,FALSE};
    fm::MixerSession a,b;
    REQUIRE(a.apply(&app,.01f,true) && !app.mute);
    REQUIRE(b.apply(&web,.18f,true));
    a.restore(&app);
    REQUIRE(app.level==.25f && app.mute && web.level==.18f);
    web.level=.7f;
    b.restore(&web);
    REQUIRE(web.level==.7f && !web.mute);
    REQUIRE(a.apply(&app,.01f,true));
    app.level=.35f;
    REQUIRE(a.apply(&app,.04f,false));
    a.restore(&app);
    REQUIRE(app.level==.35f && app.mute);
    app.unreadable=true;
    REQUIRE(!a.apply(&app,.1f,true) && app.mute && app.level==.35f);

    fm::SpotifySelection policy;
    policy.preferences("auto",true);
    auto word=policy.select(1);
    REQUIRE(!policy.should_launch(word,false,false) && policy.should_launch(word,true,false));
    REQUIRE(!policy.should_launch(word,true,true));
    policy.select(0);policy.preferences("browser",true);
    REQUIRE(!policy.should_launch(policy.select(1),true,false));
    policy.select(0);policy.preferences("app",false);
    REQUIRE(!policy.should_launch(policy.select(1),true,false));

    const std::string first=youtube_id("https://youtu.be/12345678901");
    const std::string second=youtube_id("https://youtu.be/12345678902");
    REQUIRE(first!=second && first==youtube_id("https://www.youtube.com/watch?v=12345678901"));
    std::vector<fm::Station> lists{{L"Mix","one",true},{L"Mix","two",true}};
    source_ids[0]=first; source_ids[1]=second;
    g_saved_source="Mix";g_saved_station=0;g_saved_id.clear();
    REQUIRE(initial_source(lists,false)==0);
    g_saved_id=first;
    save_state();
    g_saved_id.clear();load_state();
    std::swap(source_ids[0],source_ids[1]);
    lists[1].name=L"New name";
    REQUIRE(initial_source(lists,false)==1);
    plex_scope="plex:server:";
    g_saved_id=plex_id("42");
    REQUIRE(initial_source(lists,true)==0 && pending_source==g_saved_id);
    g_engine.start(&logf,{{L"Local Music",""},{L"Playlist","plex:mix",true},{L"Spotify","",false,1}}, {}, false, 35, 0);
    source_ids[0]="local";source_ids[2]="spotify";
    source_arrived(1,plex_id("41"));
    REQUIRE(g_engine.station_index()==0);
    source_arrived(1,plex_id("42"));
    REQUIRE(g_engine.station_index()==1 && pending_source.empty());
    pending_source=plex_id("44");
    REQUIRE(g_engine.select_station(0));
    remember_source();
    source_arrived(1,plex_id("44"));
    REQUIRE(g_engine.station_index()==0 && g_saved_id=="local");
    // Subsonic: only a server that is on is waited for, and lists reach Custom on the tick.
    subsonic_scope.clear();
    g_saved_id="subsonic:server:list:1";
    REQUIRE(initial_source(lists,true)==0 && pending_source.empty());
    subsonic_scope="subsonic:server:";
    g_saved_id=subsonic_id("playlist:7");
    REQUIRE(g_saved_id!=plex_id("playlist:7") && initial_source(lists,true)==0 && pending_source==g_saved_id);
    auto sink=server_list_sink("subsonic",{1,-1},subsonic_id);
    sink(0,"Subsonic Library",{{"subsonic-a","A","",1}},"library");
    sink(-1,"Empty",{},"playlist:6");
    sink(1,"Mix",{{"subsonic-b","B","",1}},"playlist:7");
    REQUIRE(g_engine.station_count()==3);
    take_server_lists();
    REQUIRE(source_ids[1]==subsonic_id("library") && g_engine.track_list_state(1)==1);
    REQUIRE(g_engine.station_count()==4 && g_engine.station_name(3)==L"Mix");
    REQUIRE(g_engine.station_index()==3 && pending_source.empty() && g_saved_id==subsonic_id("playlist:7"));
    REQUIRE(g_engine.select_station(0));
    remember_source();
    REQUIRE(g_engine.select_station(2) && !g_engine.media_requested(2));
    g_engine.request_media();
    REQUIRE(g_engine.media_requested(2));
    g_engine.prev_station();
    g_engine.next_station();
    REQUIRE(!g_engine.media_requested(2));
    g_engine.stop();

    // If the saved library is gone, Spotify may be the only remaining
    // source: no Next Source button can resolve the pending selection.
    std::vector<fm::Station> only{{L"Spotify","",false,1}};
    source_ids[0]="spotify";
    g_saved_id="local";
    const int start=initial_source(only,false);
    REQUIRE(start==0 && pending_source=="local");
    g_engine.start(&logf,only,{},false,35,start);
    request_selected_player(false);
    REQUIRE(!g_engine.media_requested(0) && pending_source=="local");
    request_selected_player(true);
    REQUIRE(g_engine.media_requested(0) && pending_source.empty() && g_saved_id=="spotify");
    REQUIRE(get(root/L"state.ini").find("custom_source_id=spotify")!=std::string::npos);
    g_engine.stop();

    PlaybackGate gate;
    REQUIRE(!gate.sample(false,1) && !gate.sample(true,1));
    REQUIRE(gate.sample(true,1) && gate.blocked==1);
    REQUIRE(gate.sample(true,0) && !gate.blocked);
    REQUIRE(!gate.sample(false,0));
    g_cfg.custom_text=false;
    REQUIRE(playback_input_allowed(true,false,false));
    REQUIRE(!playback_input_allowed(false,false,false) && !playback_input_allowed(true,true,false));
    REQUIRE(!playback_input_allowed(true,false,true));
    REQUIRE(wheel_input_open(true,100,219) && !wheel_input_open(true,100,220));
    REQUIRE(!wheel_input_open(true,0,40) && !wheel_input_open(false,100,105));
    REQUIRE(!wheel_input_open(true,110,100));
    std::cout<<"PASS: source recall, mixer ownership, player intent, atomic tab reset, wheel gate with text off, input timing.\n";
    return 0;
}
