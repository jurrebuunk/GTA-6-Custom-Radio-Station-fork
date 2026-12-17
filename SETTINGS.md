# Custom Radio v1.7.3 settings

Open **Pause → Custom Radio Settings**, then highlight a setting to see what it does and its factory default. Defaults below use the INI representation, not your saved values. The same help stays visible while you edit.

Switches save when flipped, list sliders save when you release them or stop adjusting, and choosing an option saves that choice. Text, recorded shortcuts and exact numeric edits use **Save**; backing out discards the draft. Type or paste a **Station name**. Backspace deletes, Enter saves, Esc cancels. The logo filename is INI-only and loads at startup. Switching apps keeps your page and unsaved text; come back to the game to continue.

**Restore default** resets the selected option immediately. **Restore all** resets just the current tab in one save. If a changed setting conflicts with a file edit, nothing is reset.

**Controls** groups controller wheel actions and keyboard shortcuts. Only seeking requires the Custom radio wheel or speaker screen. Hold **U** to rewind or **O** to seek forward. Other controller actions are in **Advanced**. Button prompt style is in **Appearance**.

**Settings** and **Advanced** refer to the in-game menu. **INI only** means the setting is kept out of the menu; its file is `plugins/gta6-custom-radio/radio.ini` under the game's `bin` folder.
Own-player settings apply only when the mod plays audio itself. When game audio is active, the game handles speaker range, direction and muffling.

## Playback & volume

| Key | Where | Default | What it does |
| --- | --- | --- | --- |
| `volume` | Settings | `90` | Sets Custom Radio volume independently. With game audio, 90% Custom roughly matches built-in stations at 100%; track loudness can differ. |
| `game_radio_volume` | Settings | `100` | Scales the built-in stations separately from Custom Radio. 100% leaves their level unchanged. The game's Media slider still applies, and the stock-volume adjustment needs its hook. |
| `shuffle` | Settings | `1` | Shuffles local, YouTube, Plex and Subsonic tracks. When Spotify is selected, the mod also asks its player to change shuffle. |
| `radio_clock` | Settings | `1` | Keeps track libraries moving while tuned away or out of range. It does not advance Spotify or live streams, or run while paused. |
| `pause_when_unfocused` | Settings | `0` | Pauses Custom when you switch to another app. The radio settings window still counts as part of the game. |
| `level_songs` | Settings | `1` | Evens out local, YouTube, Plex and Subsonic track loudness. Uses ReplayGain when present; otherwise the mod measures loudness in the background. Starts with the next track. |
| `mode` | INI only | `wheel` | Choose Custom on the wheel, by shortcut, or when Radio Off is selected. `wheel` adds a station to the wheel; `hotkey` requires assigning a toggle shortcut first; `radio_off` plays Custom when you select Radio Off. |
| `game_sound` | INI only | `1` | Uses the game's speakers and effects instead of the mod's own player. Requires wheel mode, the shipped audio index, and a working hook. |
| `music_boost` | Advanced | `6` | Adds gain to Custom music played through the game. The slider runs from -12 to +18 dB (40% = 0 dB, 60% = +6 dB). The engine limits loud peaks. Opening Settings does not rewrite an older out-of-range INI value. |
| `level_target` | Advanced | `-12` | Sets the loudness for leveled songs. A higher number is louder. The slider runs from -20 to -10 LUFS (80% = -12 LUFS). For example, -10 is louder than -16. Starts with the next track. |
| `level_mode` | Advanced | `track` | Level songs individually, or keep their differences on tagged albums. Album mode uses album ReplayGain when present and otherwise falls back to track leveling. Starts with the next track. |
| `silence_clone` | INI only | `1` | Removes stock songs from the copied station in own-player mode. |
| `mute_game_radio` | INI only | `1` | Mutes the built-in station while Custom is selected in a car using the fallback player. Has no effect with working game audio or in Radio Off mode. |
| `media_slider` | INI only | `1` | Internal mixer channel for the Media slider. Minus one disables the hook. Leave at the default unless troubleshooting; the built-in stations volume adjustment needs this hook. |

## World radios

| Key | Where | Default | What it does |
| --- | --- | --- | --- |
| `world_genre` | Settings | `any` | Choose which world radios are allowed to pick Custom. **Any taste** uses the chance slider; **Off** prevents world radios from choosing Custom; **Specific genre** uses the game's taste matching. Fixed stations are not replaced by the chance slider. Requires game audio. Affects the next time a car or location chooses a station, not radios already playing. |
| `world_share` | Settings | `10` | Chance an eligible world radio picks Custom in Any taste mode. This is a percentage of eligible picks, not a percentage of all nearby vehicles. Affects the next time a car or location chooses a station, not radios already playing. |
| `play_outside_car` | INI only | `1` | Keeps Custom audible after you exit the car in own-player mode. The car radio must stay on and tuned to Custom. |
| `outside_range` | INI only | `35` | Controls how far Custom carries from your car in own-player mode. Range: 5-100 m. |
| `outside_volume` | INI only | `0.7` | Sets the level just outside your car in own-player mode. |
| `car_muffle` | INI only | `0.5` | Controls how muffled your car radio sounds outside in own-player mode. |
| `play_from_radios` | INI only | `1` | Plays from nearby speakers tuned to Custom in own-player mode. |
| `radio_range` | INI only | `15` | Controls how far Custom carries from speakers in own-player mode. Range: 5-100 m. |
| `radio_volume` | INI only | `0.8` | Sets the level next to a world speaker in own-player mode. |
| `spatial_sound` | INI only | `1` | Simulates direction and extra muffling in own-player mode. |

## Wheel & appearance

| Key | Where | Default | What it does |
| --- | --- | --- | --- |
| `station_name` | Settings | `Custom` | Changes the name of Custom on the radio wheel. Requires the mod's custom station text. Reopen the radio wheel to see the new name. |
| `custom_text` | INI only | `1` | Gives Custom its own name and song text on the radio wheel. |
| `station_icon` | INI only | `-1` | Fallback game icon: -1 uses the hidden Thrillbilly slot, 0 the legacy icon and 1-22 a numbered station. The default CUSTOM artwork uses the hidden slot. |
| `custom_logo` | INI only | `logo.png` | Your image in the radio folder takes priority. With no `logo.png`, the default and legacy slot use the CUSTOM image embedded in the plugin. Leave this setting empty for a game icon only. Loaded at startup. A `<name>-off.png` beside it (e.g. `logo-off.png`) shows instead while Custom isn't tuned in. |
| `song_cover` | Settings | `1` | While a Subsonic song plays on Custom (tuned in, radio on), Custom's logo on the wheel shows the song's album cover, cut square from its middle; otherwise the logo. Needs `covers=1` in `subsonic.ini`, Custom's own logo (`custom_logo`) and VISE 0.4 or later. The cover is copied into VISE's `scripts\gta6-custom-radio-covers` while it is shown. |
| `song_lines` | Settings | `1` | Shows the song title and artist under the station name on the wheel. Requires custom station text. Reopen the wheel to see the change. |
| `show_song` | INI only | `1` | Allows song information in the main label via the wheel text template. |
| `wheel_text` | INI only | `"{station}"` | Formats the main wheel label with station name, song or artist. Use `{station}`, `{title}`, `{artist}`, `{song}` and `~n~` for a line break. |
| `song_max_chars` | INI only | `40` | Limits wheel track text to 1-128 characters. Zero removes the limit. |
| `song_bar` | Settings | `1` | Shows track progress and duration on the wheel and speaker screens. |
| `now_playing` | Settings | `1` | Choose when the song title and artist pop up on screen. **Off** disables it. **On radio changes** includes skips, radio on, station changes and Custom source changes. **Every song** also shows it for new tracks on Custom. |
| `now_playing_seconds` | Advanced | `4` | The meter shows 500-10,000 ms. Exact entry and the INI use seconds (0.5-10). |
| `now_playing_x` | INI only | `0.0165` | Position of the card's left edge as a fraction of the screen width. |
| `now_playing_y` | INI only | `0.695` | Preferred bottom edge as a fraction of screen height. Moves up to clear the controls or a detected HUD panel. |
| `bar_x` | INI only | `0.4350` | Horizontal start of the wheel progress bar, relative to screen width. |
| `bar_y` | INI only | `0.2850` | Vertical position of the wheel progress bar, relative to screen height. |
| `bar_width` | INI only | `0.1220` | Width of the wheel progress bar as a fraction of screen width. |
| `bar_height` | INI only | `0.0055` | Thickness of the wheel progress bar as a fraction of screen height. |
| `bar_text` | INI only | `0.0250` | Size of the progress bar's time labels, relative to screen height. |
| `bar_color` | INI only | `FD8AB4` | Progress fill color: RRGGBB, or RRGGBBAA to include opacity. |
| `show_controls` | Settings | `1` | Shows animated keyboard, PlayStation or Xbox icons on the wheel and supported speaker screens. It does not hide Settings guidance. |
| `vol_bar_height` | INI only | `0.085` | Height of the wheel volume indicator relative to screen height. |
| `vol_bar_seconds` | INI only | `2` | After a volume change the bar stays on the open wheel for 0-10 seconds, then fades over half a second. Zero starts the fade immediately. |
| `speaker_bar_x` | INI only | `0.4350` | Horizontal position of the progress bar on speaker screens. |
| `speaker_bar_y` | INI only | `0.2800` | Vertical position of the progress bar on speaker screens. |

## Controls

| Key | Where | Default | What it does |
| --- | --- | --- | --- |
| `key_toggle` | Settings | Unassigned | Optional in wheel mode. LarpCity uses F8 for vehicle camera auto-centering. |
| `key_pause` | Settings | `PAUSE` | Pauses or resumes the current Custom source. |
| `key_next_track` | Settings | `END` | Skips to the next track in the current source. |
| `key_prev_track` | Settings | `HOME` | Plays the previous track in the current source. |
| `key_vol_up` | Settings | `=` | Raises Custom volume by five points without opening the wheel. |
| `key_vol_down` | Settings | `-` | Lowers Custom volume by five points without opening the wheel. |
| `pad_toggle` | Advanced | Unassigned | Turns Custom on or off in the car. |
| `pad_pause` | Advanced | Unassigned | Pauses or resumes the current Custom source. |
| `pad_next_track` | Advanced | Unassigned | Skips to the next track in the current source. |
| `pad_prev_track` | Advanced | Unassigned | Plays the previous track in the current source. |
| `pad_vol_up` | Advanced | Unassigned | Raises Custom volume by five points without opening the wheel. |
| `pad_vol_down` | Advanced | Unassigned | Lowers Custom volume by five points without opening the wheel. |
| `pad_shuffle` | Advanced | Unassigned | Temporarily toggles shuffle; asks Spotify to change shuffle if selected. |
| `scrub_step_seconds` | Controls → Radio wheel | `5` | On the Custom wheel or speaker screen, use R2/RT to fast-forward or L2/LT to rewind. Full presses move 1 to 20 seconds per step; a light press moves one second. Hold to repeat. |
| `key_scrub_fwd` | Settings | `O` | Hold to seek forward in one-second steps with the Custom radio wheel or speaker screen open. |
| `key_scrub_back` | Settings | `U` | Hold to seek backward in one-second steps with the Custom radio wheel or speaker screen open. |
| `key_shuffle` | Settings | Unassigned | Temporarily toggles shuffle; asks Spotify to change shuffle if selected. |
| `wheel_volume` | Settings | `1` | Use the volume buttons on the car wheel or a supported speaker screen. Custom and built-in stations have separate levels. Both levels save automatically and persist after restart. The optional anytime shortcuts are independent. |
| `button_names` | Settings | `auto` | Controls labels in Settings, the radio wheel and supported speaker screens. Automatic follows the controller in use; forcing a style does not change bindings. |
| `pad_wheel_vol_up` | Settings | `Y` | Raises the current station's volume on the wheel or a supported speaker screen. |
| `pad_wheel_vol_down` | Settings | `B` | Lowers the current station's volume on the wheel or a supported speaker screen. |
| `volume_step` | Settings | `5` | 1 to 10 percentage points per wheel press. Other volume shortcuts stay at five. |
| `pad_wheel_next_track` | Settings | `UP` | Next song with Custom selected on the wheel or a supported speaker screen. |
| `pad_wheel_prev_track` | Settings | `DOWN` | Previous song with Custom selected on the wheel or a supported speaker screen. |
| `pad_wheel_source` | Settings | `X` | Switches Custom's source from the wheel or a supported speaker. |
| `pad_next_source` | Advanced | Unassigned | Cycles forward through Custom's available music sources. |
| `pad_prev_source` | Advanced | Unassigned | Cycles backward through Custom's available music sources. |
| `key_next_source` | Settings | `PGDN` | Cycles forward through Custom's available music sources. |
| `key_prev_source` | Settings | `PGUP` | Cycles backward through Custom's available music sources. |

## Music sources

**Local Files** under **Sources → Library** lists the supported audio in the music folder and its subfolders. Use **Open Music Folder** to manage it in Explorer, or **Refresh list** after external edits. If the selected file is replaced before you confirm, nothing is moved. Deleted songs keep their original folder inside a separate recovery entry: to restore `removed-music\{entry}\Album\intro.wav`, move the file back to `music\Album\intro.wav`. If that name is already in use, keep both files rather than overwriting one.

**Plex** is configured in `plex.txt` next to `radio.ini`. It stores the server, access token, playlists/library selection and cache limit. Edit it outside the game and restart to reconnect. The game menu does not display the access token.

**Subsonic** servers (Navidrome, Gonic and others) are configured in `subsonic.ini` next to `radio.ini`. It stores the server, username, password, the choice of library, shuffle and playlist sources, a bitrate limit, the cache limit and whether to download album covers. Edit it outside the game and restart to reconnect. The game menu does not display the login. See [Subsonic](README.md#subsonic-navidrome-gonic-and-others) for each key.

| Key | Where | Default | What it does |
| --- | --- | --- | --- |
| `youtube_auto_download` | INI only | `1` | Downloads missing helper tools for YouTube playback. If disabled, install yt-dlp, Deno and FFmpeg in the mod's tools folder yourself. |
| `youtube_auto_update` | INI only | `1` | Checks for a newer YouTube downloader when the game starts. |
| `youtube_cache_mb` | Advanced | `2048` | Sets the YouTube disk cache limit in MiB. Drag in 256 MiB steps or select the slider for presets or exact entry. Above 16 GiB (16,384 MiB), the menu warns about disk use. Exact entry allows up to 1,000,000 MiB. Off disables disk caching, not playback. |
| `spotify` | Settings | `1` | Adds Spotify to Custom Radio's sources. The desktop app can play through the game; web playback is not captured. Changes the source list when saved. |
| `spotify_player` | Advanced | `auto` | Automatic prefers the desktop app, which supports the game's directional sound and muffling. The web player uses your browser's audio directly. Takes effect next time you select Spotify. |
| `spotify_launch` | Advanced | `1` | Starts the closed Spotify desktop app when you request playback, not just because Spotify was saved as the last source. Does not open the web player. Used the next time you select Spotify. |
| `spotify_boost` | Advanced | `0` | Adds gain to Spotify audio captured and played through the game. Uses desktop app capture and adds gain on top of automatic leveling. The slider runs from -12 to +18 dB (40% = 0 dB). The web player is unaffected. Opening Settings does not rewrite an older out-of-range INI value. |
| `apple_music` | INI only | `0` | Adds Apple Music if the mod was built with experimental support. Not available in the standard build. |
| `apple_music_player` | INI only | `auto` | Chooses which Apple Music app or web session to control. Experimental builds also support `window` for window-title metadata. |
| `apple_music_launch` | INI only | `1` | Opens Apple Music when its source is selected and no player is open. |
