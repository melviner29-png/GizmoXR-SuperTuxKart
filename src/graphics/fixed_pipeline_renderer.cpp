//  SuperTuxKart - a fun racing game with go-kart
//  Copyright (C) 2015 SuperTuxKart-Team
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

#ifndef SERVER_ONLY
#include "graphics/fixed_pipeline_renderer.hpp"
#include "config/user_config.hpp"
#include "graphics/camera/camera.hpp"
#include "graphics/irr_driver.hpp"
#include "graphics/render_target.hpp"
#include "modes/world.hpp"
#include "physics/physics.hpp"
#include "utils/profiler.hpp"

#include <ISceneManager.h>
#include <IVideoDriver.h>
#include <ICameraSceneNode.h>
#include <cmath>
#include "utils/log.hpp"
#ifdef UWP_BUILD
extern "C" bool GizmoXRBeginStereoFrame();
extern "C" bool GizmoXRCaptureEye(int,int,int);
extern "C" bool GX52Enable(int,int);
extern "C" bool GX52Capture(const float*);
extern "C" long long GX52Clock();
extern "C" void GX74Record(int,long long);
extern "C" void GX75BeginDraw();
extern "C" void GX75EndDraw();
extern "C" void GX52Stats(long long,bool);
extern "C" bool GizmoXRIsPoseReady();
extern "C" void GizmoXRSkipNextSceneAnimation();
#endif

void FixedPipelineRenderer::onLoadWorld()
{
    
}

void FixedPipelineRenderer::onUnloadWorld()
{
    
}

void FixedPipelineRenderer::render(float dt, bool is_loading)
{
    World *world = World::getWorld(); // Never NULL.

    irr_driver->getVideoDriver()->beginScene(/*backBuffer clear*/ true,
                                             /*zBuffer*/ true,
                                             irr_driver->getClearColor());
    
    irr_driver->getVideoDriver()->enableMaterial2D();

    RaceGUIBase *rg = world->getRaceGUI();
    if (rg) rg->update(dt);


    for(unsigned int i=0; i<Camera::getNumCameras(); i++)
    {
        Camera *camera = Camera::getCamera(i);

        std::ostringstream oss;
        oss << "drawAll() for kart " << i;
        PROFILER_PUSH_CPU_MARKER(oss.str().c_str(), (i+1)*60,
                                 0x00, 0x00);
        camera->activate();
        rg->preRenderCallback(camera);   // adjusts start referee

#ifdef UWP_BUILD

        const bool gxEligible=!is_loading && world->getPhase()<WorldStatus::RESULT_DISPLAY_PHASE && Camera::getNumCameras()==1;
const bool gxPoseReady=gxEligible && GizmoXRIsPoseReady();
const bool gxFrameReady=gxPoseReady && GizmoXRBeginStereoFrame();
const int gxState=!gxEligible?0:!gxPoseReady?1:!gxFrameReady?2:3;
static unsigned int gxSeen=0;
if(!(gxSeen & (1u<<gxState))){gxSeen|=1u<<gxState; Log::info("GizmoXR","Stereo gate=%d loading=%d cameras=%u",gxState,(int)is_loading,(unsigned int)Camera::getNumCameras());}
if(gxFrameReady){
            auto* node=camera->getCameraSceneNode();
            const auto pos=node->getPosition(), target=node->getTarget();
            const auto original=node->getProjectionMatrix();
            const bool ortho=node->isOrthogonal();
            auto right=node->getUpVector().crossProduct(target-pos); right.normalize();
            const auto size=irr_driver->getActualScreenSize();
            const bool gxWide=!ortho && GX52Enable(size.Width,size.Height);
            const long long gxStart=GX52Clock();
            bool gxUsedWide=false;
            for(int eye=gxWide?-1:0;eye<2;++eye){
                if(eye==1 || (gxWide && eye==0)){
                    irr_driver->getVideoDriver()->beginScene(true,true,irr_driver->getClearColor());
                    irr_driver->getVideoDriver()->enableMaterial2D();
                    GizmoXRSkipNextSceneAnimation();
                }
                const auto offset=right*((eye<0?0.0f:(eye==0?-0.5f:0.5f))*0.06485f);
                node->setPosition(pos+offset); node->updateAbsolutePosition(); node->setTarget(target+offset);
                float l=eye==0?-1.60033453f:-0.96568877f,r=eye==0?0.96568877f:1.60033453f;
                if(eye<0){l=-1.93f;r=1.93f;}
                float d=std::tan(-0.9599f),u=std::tan(0.7679f);
                auto projection=original;
                projection[0]=2.0f/(r-l); projection[5]=2.0f/(u-d);
                projection[8]=-(r+l)/(r-l); projection[9]=-(u+d)/(u-d);
                node->setProjectionMatrix(projection,false);
                camera->activate();
                if(eye<0) GX75BeginDraw();
                const long long gx74SceneStart=GX52Clock();
                irr_driver->getSceneManager()->drawAll();
                if(eye<0){
                    GX74Record(0,GX52Clock()-gx74SceneStart);
                    GX75EndDraw();
                    gxUsedWide=GX52Capture(node->getProjectionMatrix().pointer());
                    if(gxUsedWide)break;
                    continue; // Re-render both native eyes on failure, without advancing animation.
                }
                const bool gxCaptured=GizmoXRCaptureEye(eye,size.Width,size.Height); static unsigned int gxCaptureSeen=0; const unsigned int gxBit=1u<<(eye*2+(gxCaptured?1:0)); if(!(gxCaptureSeen & gxBit)){gxCaptureSeen|=gxBit; Log::info("GizmoXR","Eye=%d capture=%d size=%dx%d",eye,(int)gxCaptured,(int)size.Width,(int)size.Height);}
            }
            GX52Stats(gxStart,gxUsedWide);
            node->setPosition(pos); node->updateAbsolutePosition(); node->setTarget(target); node->setProjectionMatrix(original,ortho); node->render();
        } else
#endif
        irr_driver->getSceneManager()->drawAll();

        PROFILER_POP_CPU_MARKER();

        // Note that drawAll must be called before rendering
        // the bullet debug view, since otherwise the camera
        // is not set up properly. This is only used for
        // the bullet debug view.
        if (UserConfigParams::m_artist_debug_mode)
            Physics::get()->draw();
    }   // for i<world->getNumKarts()

    // For GEVulkanDriver
    irr_driver->getSceneManager()->setActiveCamera(NULL);

    // Set the viewport back to the full screen for race gui
    irr_driver->getVideoDriver()->setViewPort(core::recti(0, 0,
                                              UserConfigParams::m_width,
                                              UserConfigParams::m_height));

    for(unsigned int i=0; i<Camera::getNumCameras(); i++)
    {
        Camera *camera = Camera::getCamera(i);
        irr_driver->getSceneManager()->setActiveCamera(
            camera->getCameraSceneNode());
        std::ostringstream oss;
        oss << "renderPlayerView() for kart " << i;

        PROFILER_PUSH_CPU_MARKER(oss.str().c_str(), 0x00, 0x00, (i+1)*60);
        rg->renderPlayerView(camera, dt);
        PROFILER_POP_CPU_MARKER();

    }  // for i<getNumKarts

    // Either render the gui, or the global elements of the race gui.
    GUIEngine::render(dt, is_loading);

    if (irr_driver->getRenderNetworkDebug() && !is_loading)
        irr_driver->renderNetworkDebug();

    // Render the profiler
    if(UserConfigParams::m_profiler_enabled)
    {
        PROFILER_DRAW();
    }

#ifdef DEBUG
    drawDebugMeshes();
#endif

    irr_driver->getVideoDriver()->endScene();
    
}

std::unique_ptr<RenderTarget> FixedPipelineRenderer::createRenderTarget(const irr::core::dimension2du &dimension,
                                                                        const std::string &name)
{
    return std::unique_ptr<RenderTarget>(new GL1RenderTarget(dimension, name));
}
#endif
