//
//  SuperTuxKart - a fun racing game with go-kart
//  Copyright (C) 2006-2015 Patrick Ammann <pammann@aro.ch>
//  Copyright (C) 2008-2015 Patrick Ammann <pammann@aro.ch>, Joerg Henrichs
//
//  This program is free software; you can redistribute it and/or
//  modify it under the terms of the GNU General Public License
//  as published by the Free Software Foundation; either version 3
//  of the License, or (at your option) any later version.
//
//  This program is distributed in the hope that it will be useful,
//  but WITHOUT ANY WARRANTY; without even the implied warranty of
//  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//  GNU General Public License for more details.
//
//  You should have received a copy of the GNU General Public License
//  along with this program; if not, write to the Free Software
//  Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

#if defined(UWP_BUILD) && defined(ENABLE_SOUND)
#include <winsock2.h>
#pragma comment(lib,"ws2_32.lib")
#endif
#include "audio/music_manager.hpp"

#include <assert.h>
#include <fstream>

#ifdef ENABLE_SOUND
#  include <AL/al.h>
#  include <AL/alc.h>
#endif

#include "audio/music_ogg.hpp"
#include "audio/sfx_manager.hpp"
#include "audio/sfx_openal.hpp"
#include "config/user_config.hpp"
#include "io/file_manager.hpp"
#include "utils/stk_process.hpp"
#include "utils/string_utils.hpp"

#if defined(UWP_BUILD) && defined(ENABLE_SOUND)
// GX89: render the game once. Only the audio worker uses the TV context.
#include <atomic>
#include <chrono>
#include <thread>
#include <mutex>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cwchar>
extern "C" void GizmoXRDiagnosticLog(const char*);
namespace GX89 {
using Render=void(ALC_APIENTRY *)(ALCdevice*,ALCvoid*,ALCsizei);
using Local=ALCboolean(ALC_APIENTRY *)(ALCcontext*);
using Open=ALCdevice*(ALC_APIENTRY *)(const ALCchar*);
using Supported=ALCboolean(ALC_APIENTRY *)(ALCdevice*,ALCsizei,ALCenum,ALCenum);
struct Target { unsigned char ip[4]{}, id[16]{}; bool active=false; };
static Target target;
static std::mutex guard;
static const int frames=240, buffers=8;
struct Sender {
#ifdef _WIN32
    SOCKET fd=INVALID_SOCKET;
    bool winsock=false;
    Sender(){
        WSADATA data{};
        winsock=WSAStartup(MAKEWORD(2,2),&data)==0;
        if(!winsock)return;
        fd=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
        u_long yes=1;
        if(fd!=INVALID_SOCKET && ioctlsocket(fd,FIONBIO,&yes)){
            closesocket(fd); fd=INVALID_SOCKET;
        }
    }
    ~Sender(){if(fd!=INVALID_SOCKET)closesocket(fd);if(winsock)WSACleanup();}
#else
    int fd=socket(AF_INET,SOCK_DGRAM|SOCK_NONBLOCK,0);
    ~Sender(){if(fd>=0)close(fd);}
#endif
    uint32_t seq=0;
    unsigned errors=0;
    void sendBlock(const int16_t* pcm){
        Target t;
        {std::lock_guard<std::mutex> lock(guard); t=target;}
        if(!t.active)return;
        sockaddr_in dest{};
        dest.sin_family=AF_INET;dest.sin_port=htons(9003);
        std::memcpy(&dest.sin_addr,t.ip,4);
        // Fixed 984 bytes, LE on x64 and arm64. Session tag is not a secret.
        char packet[984];
        std::memcpy(packet,"GX89",4);
        std::memcpy(packet+4,t.id,16);
        std::memcpy(packet+20,&seq,4);
        std::memcpy(packet+24,pcm,960);
        if(sendto(fd,packet,sizeof(packet),0,reinterpret_cast<sockaddr*>(&dest),sizeof(dest))!=984)++errors;
        if(++seq==1 || seq%6000==0){
            char line[112]; sprintf_s(line,sizeof(line),"GX89 UDP blocks=%u errors=%u",unsigned(seq),errors);
            GizmoXRDiagnosticLog(line);
        }
    }
};
struct Mix {
    ALCdevice *loop=nullptr;
    ALCcontext *game=nullptr, *tv=nullptr;
    Local local=nullptr;
    Render render=nullptr;
    std::atomic<int> stage{0};
    std::thread worker;
    void pump(){
        if(!local(tv)){stage=-1;return;}
        ALuint source=0, ids[buffers]{};
        alGenSources(1,&source);
        alGenBuffers(buffers,ids);
        int16_t samples[frames*2]{};
        for(auto id:ids)alBufferData(id,AL_FORMAT_STEREO16,samples,sizeof(samples),48000);
        alSourceQueueBuffers(source,buffers,ids);
        alSourcePlay(source);
        if(alGetError()!=AL_NO_ERROR){
            local(nullptr);stage=-1;return;
        }
        Sender output;
        int starting=0;
        stage.compare_exchange_strong(starting,1);
        using namespace std::chrono;
        auto next=steady_clock::now();
        int spare=0;
        unsigned drops=0;
        while(stage.load()==1){
            render(loop,samples,frames);
            ALint done=0;
            alGetSourcei(source,AL_BUFFERS_PROCESSED,&done);
            while(done-->0 && spare<buffers){
                ALuint id=0;
                alSourceUnqueueBuffers(source,1,&id);
                if(!id)break;
                ids[spare++]=id;
            }
            if(spare){
                const ALuint id=ids[--spare];
                alBufferData(id,AL_FORMAT_STEREO16,samples,sizeof(samples),48000);
                alSourceQueueBuffers(source,1,&id);
                ALint state=0;
                alGetSourcei(source,AL_SOURCE_STATE,&state);
                if(state!=AL_PLAYING)alSourcePlay(source);
            }else if(++drops%200==0)GizmoXRDiagnosticLog("GX89 TV queue full");
            output.sendBlock(samples);
            next+=milliseconds(5);
            auto now=steady_clock::now();
            if(now-next>milliseconds(10))next=now;
            std::this_thread::sleep_until(next);
        }
        alSourceStop(source); alDeleteSources(1,&source); alDeleteBuffers(buffers,ids);
        local(nullptr);
    }
    bool start(ALCdevice* device,ALCcontext* context){
        if(!alcIsExtensionPresent(nullptr,"ALC_SOFT_loopback") ||
           !alcIsExtensionPresent(device,"ALC_EXT_thread_local_context"))return false;
        auto open=reinterpret_cast<Open>(alcGetProcAddress(nullptr,"alcLoopbackOpenDeviceSOFT"));
        auto supports=reinterpret_cast<Supported>(alcGetProcAddress(nullptr,"alcIsRenderFormatSupportedSOFT"));
        render=reinterpret_cast<Render>(alcGetProcAddress(nullptr,"alcRenderSamplesSOFT"));
        local=reinterpret_cast<Local>(alcGetProcAddress(device,"alcSetThreadContext"));
        if(!open || !supports || !render || !local)return false;
        // ALC_FORMAT_CHANNELS_SOFT, ALC_STEREO_SOFT, ALC_FORMAT_TYPE_SOFT, ALC_SHORT_SOFT
        const ALCint attrs[]={ALC_FREQUENCY,48000,0x1990,0x1501,0x1991,0x1402,0};
        loop=open(nullptr);
        if(!loop || !supports(loop,48000,0x1501,0x1402))return false;
        game=alcCreateContext(loop,attrs);
        if(!game || !alcMakeContextCurrent(game))return false;
        tv=context; stage=0;
        try{worker=std::thread(&Mix::pump,this);}catch(...){return false;}
        for(int i=0;i<2000 && stage.load()==0;++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return stage.load()==1;
    }
    void stop(){
        if(worker.joinable()){stage=2;worker.join();}
        if(game){
            if(alcGetCurrentContext()==game)alcMakeContextCurrent(nullptr);
            alcDestroyContext(game); game=nullptr;
        }
        if(loop){alcCloseDevice(loop);loop=nullptr;}
        tv=nullptr;
    }
    ~Mix(){stop();}
};
static Mix mix;
}
extern "C" void GX89Peer(const wchar_t* host,const wchar_t* hello){
    GX89::Target t;
    unsigned part[4]{};
    if(host && hello && std::wcslen(hello)==37 &&
       std::swscanf(host,L"%u.%u.%u.%u",part,part+1,part+2,part+3)==4){
        for(int i=0;i<4;++i)t.ip[i]=static_cast<unsigned char>(part[i]);
        for(int i=0;i<16;++i)t.id[i]=static_cast<unsigned char>(hello[5+i]);
        t.active=true;
    }
    std::lock_guard<std::mutex> lock(GX89::guard);
    GX89::target=t;
}
#endif

MusicManager* music_manager= NULL;


MusicManager::MusicManager()
{
    m_current_music= NULL;
    m_initialized = false;
    setMasterMusicVolume(UserConfigParams::m_music_volume);

    //FIXME: I'm not sure that this code goes here
#ifdef ENABLE_SOUND
    if (UserConfigParams::m_enable_sound)
    {
#if defined(__APPLE__) && !defined(NDEBUG)
        // HACK: On OSX, when OpenAL is initialized, breaking in a debugger
        // causes my iTunes music to stop too, which is highly annoying ;) so in
        // debug mode, require a restart to enable sound
        if (UserConfigParams::m_sfx || UserConfigParams::m_music)
        {
#endif
            ALCdevice* device = alcOpenDevice(NULL); //The default sound device
            
            if (device == NULL)
            {
                Log::warn("MusicManager", "Could not open the default sound "
                                          "device.");
                m_initialized = false;
            }
            else
            {
                ALCcontext* context = alcCreateContext(device, NULL);
        
                if (context == NULL)
                {
                    Log::warn("MusicManager", "Could not create a sound "
                                              "context.");
                    m_initialized = false;
                }
                else
                {
#ifdef UWP_BUILD
                    if(GX89::mix.start(device,context)){
                        m_initialized=true;
                        GizmoXRDiagnosticLog("GX89 loopback ready 48000 stereo + TV");
                    }else{
                        GX89::mix.stop();
                        m_initialized=alcMakeContextCurrent(context)==ALC_TRUE;
                        GizmoXRDiagnosticLog("GX89 loopback unavailable, original TV path");
                        if(!m_initialized){alcDestroyContext(context);alcCloseDevice(device);}
                    }
#else
                    alcMakeContextCurrent(context);
                    m_initialized = true;
#endif
                }
            }
#if defined(__APPLE__) && !defined(NDEBUG)
        }
#endif
        alGetError(); //Called here to clear any non-important errors found
    }
#endif

    loadMusicInformation();
}  // MusicManager

//-----------------------------------------------------------------------------
MusicManager::~MusicManager()
{
    for(std::map<std::string,MusicInformation*>::iterator
        i=m_all_music.begin(); i!=m_all_music.end(); i++)
    {
        delete i->second;
        i->second = NULL;
    }

#ifdef ENABLE_SOUND
    if(m_initialized)
    {
        ALCcontext* context = alcGetCurrentContext();
#ifdef UWP_BUILD
        if(GX89::mix.tv){
            context=GX89::mix.tv;
            GX89::mix.stop();
        }
#endif
        ALCdevice* device = alcGetContextsDevice( context );

        alcMakeContextCurrent( NULL );
        alcDestroyContext( context );

        alcCloseDevice( device );
    }
#endif
}   // ~MusicManager

//-----------------------------------------------------------------------------
void MusicManager::loadMusicInformation()
{
    // Load music files from data/music, and dirs defined in
    // SUPERTUXKART_MUSIC_PATH
    std::vector<std::string> allMusicDirs=file_manager->getMusicDirs();
    for(std::vector<std::string>::iterator dir=allMusicDirs.begin();
                                           dir!=allMusicDirs.end(); dir++)
    {
        loadMusicFromOneDir(*dir);
    }   // for dir
}   // loadMusicInformation

 //----------------------------------------------------------------------------
void MusicManager::loadMusicFromOneDir(const std::string& dir)
{
    std::set<std::string> files;
    file_manager->listFiles(files, dir, /*is_full_path*/ true);
    for(std::set<std::string>::iterator i  = files.begin();
                                        i != files.end(); ++i)
    {
        if(StringUtils::getExtension(*i)!="music") continue;
        MusicInformation *mi =  MusicInformation::create(*i);
        if(mi)
            m_all_music[StringUtils::getBasename(*i)] = mi;
    }   // for i

} // loadMusicFromOneDir

//-----------------------------------------------------------------------------
void MusicManager::addMusicToTracks()
{
    for(std::map<std::string,MusicInformation*>::iterator
        i=m_all_music.begin(); i!=m_all_music.end(); i++)
    {
        if(!i->second)
        {
            Log::warn("MusicManager", "Can't find music file '%s' - ignored.",
                      i->first.c_str());
            continue;
        }
        i->second->addMusicToTracks();
    }
}   // addMusicToTracks

//-----------------------------------------------------------------------------
/** Special shortcut vor overworld (which skips other phases where the music
 *  would normally be started.
 */
void MusicManager::startMusic()
{
    if (m_current_music.load() != NULL && UserConfigParams::m_music)
        SFXManager::get()->queue(SFXManager::SFX_MUSIC_START, m_current_music);
}   // startMusic

//-----------------------------------------------------------------------------
/** Schedules the indicated music to be played next.
 *  \param mi Music information of the music to be played.
 *  \param start_right_now
 */
void MusicManager::startMusic(MusicInformation* mi, bool start_right_now)
{
    if (STKProcess::getType() != PT_MAIN || !m_initialized)
        return;

    if (!UserConfigParams::m_music)
    {
        // Save it so it can be turned on later in options menu
        m_current_music = mi;
        return;
    }

    if (!mi)
    {
        // NULL music will stop current music
        clearCurrentMusic();
        return;
    }

    SFXManager::get()->queue(start_right_now ? SFXManager::SFX_MUSIC_START
                                             : SFXManager::SFX_MUSIC_WAITING,
                             mi);
}   // startMusic

//-----------------------------------------------------------------------------
/** Queues a stop current music event for the audio thread.
 */
void MusicManager::stopMusic()
{
    if (m_current_music.load() != NULL)
        SFXManager::get()->queue(SFXManager::SFX_MUSIC_STOP, m_current_music);
}   // stopMusic

//-----------------------------------------------------------------------------
/** Insert a command into the sfx queue to pause the current music.
 */
void MusicManager::pauseMusic()
{
    if (m_current_music.load() != NULL)
        SFXManager::get()->queue(SFXManager::SFX_MUSIC_PAUSE, m_current_music);
}   // pauseMusic

//-----------------------------------------------------------------------------
/** Inserts a resume current music event into the queue.
 */
void MusicManager::resumeMusic()
{
    if (m_current_music.load() != NULL)
        SFXManager::get()->queue(SFXManager::SFX_MUSIC_RESUME, m_current_music);
}   // resumeMusic

//-----------------------------------------------------------------------------
/** Switches to fast (last lap ) music (if defined for the current music).
 */
void MusicManager::switchToFastMusic()
{
    if (m_current_music.load() != NULL)
        SFXManager::get()->queue(SFXManager::SFX_MUSIC_SWITCH_FAST,
                                m_current_music);
}   // switchToFastMusic

//-----------------------------------------------------------------------------
/** Queues a command to temporarily change the volume. This is used to make
 *  the music a bit quieter while the 'last lap fanfare' is being played.
 *  \param gain The temporary volume value.
 */
void MusicManager::setTemporaryVolume(float gain)
{
    if (m_current_music.load() != NULL)
        SFXManager::get()->queue(SFXManager::SFX_MUSIC_SET_TMP_VOLUME,
                                 m_current_music, gain);
}   // setTemporaryVolume

//-----------------------------------------------------------------------------
/** Queues a command for the sfx manager to reset a temporary volume change.
 */
void MusicManager::resetTemporaryVolume()
{
    if (m_current_music.load() != NULL)
        SFXManager::get()->queue(SFXManager::SFX_MUSIC_DEFAULT_VOLUME,
                                 m_current_music);
}   // resetTemporaryVolume

//-----------------------------------------------------------------------------
/** Sets the master music volume.
 *  \param gain The volume.
 */
void MusicManager::setMasterMusicVolume(float gain)
{
    if(gain > 1.0)
        gain = 1.0f;
    if(gain < 0.0f)
        gain = 0.0f;

    m_master_gain = gain;
    if (m_current_music.load() != NULL)
    {
        // Sets the music volume to m_master_gain
        SFXManager::get()->queue(SFXManager::SFX_MUSIC_DEFAULT_VOLUME,
                                 m_current_music);
    }

    UserConfigParams::m_music_volume = m_master_gain;
}   // setMasterMusicVolume

//-----------------------------------------------------------------------------
/** @throw runtime_error if the music file could not be found/opened
*/
MusicInformation* MusicManager::getMusicInformation(const std::string& filename)
{
    if(filename=="")
    {
        return NULL;
    }
    const std::string basename = StringUtils::getBasename(filename);
    std::map<std::string, MusicInformation*>::iterator p;
    p = m_all_music.find(basename);
    if(p==m_all_music.end())
    {
        // Note that this might raise an exception
        MusicInformation *mi = MusicInformation::create(filename);
        if(mi)
        {
            SFXManager::get()->queue(SFXManager::SFX_MUSIC_DEFAULT_VOLUME, mi);
            m_all_music[basename] = mi;
        }
        return mi;
    }
    return p->second;
}   // getMusicInformation

//----------------------------------------------------------------------------
