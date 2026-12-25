#include <stdlib.h>
#include <stdio.h>
#include <SDL3/SDL.h>
#include "renderer.h"
#include "win_i_o.h"

// this file contains code for windows,event,input/output management
SDL_Window* win=NULL;
static bool is_proc_running=true;
static SDL_Renderer* sdl_renderer=NULL;
static SDL_Texture* sdl_texture=NULL;
static int tex_w=0;
static int tex_h=0;
static uint32_t* pixel_buffer=NULL;
static int pb_w=0;
static int pb_h=0;






// Removes consecutive events matching event.type
// Returns the total number of events in the batch
int collect_batch(SDL_Event event)
{
    int count = 1;  // event is already filled
    SDL_Event next;

    while (SDL_PeepEvents(&next, 1, SDL_PEEKEVENT,
                          SDL_EVENT_FIRST, SDL_EVENT_LAST) > 0 &&
           (next.type == event.type || (event.type==SDL_EVENT_KEY_DOWN && next.type==SDL_EVENT_KEY_UP)))
    {
        if (SDL_PeepEvents(&next, 1, SDL_GETEVENT,
                           SDL_EVENT_FIRST, SDL_EVENT_LAST) <= 0)
            break;
        count++;
    }
    // printf("Current event is %u and next is %u\n",event.type,next.type);
    return count;
}

void get_window_size(int* w,int* h){
if(win!=NULL){
SDL_GetWindowSizeInPixels(win,w,h);
return;
}
printf("Failed to get window size");

}

void set_up_event_handler(){
// this method will set up your event handler 
if(win==NULL){
    printf("No windows has been created\n");
    return;
}
    while (is_proc_running)
    {
        SDL_Event event;
        while (SDL_PollEvent(&event))
        {
            int batch=collect_batch(event);
            
            
            switch (event.type)
            {
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                SDL_DestroyWindow(win);
                SDL_Quit();
                is_proc_running=false;
                printf("Window destroyed\n");
                break;
            case SDL_EVENT_WINDOW_RESIZED:
            case SDL_EVENT_WINDOW_MAXIMIZED:
            case SDL_EVENT_WINDOW_RESTORED:
                {
                    // MAXIMIZED / RESTORED don't carry the new dims in data1/data2,
                    // and pixel size on HiDPI can differ from logical size, so ask
                    // SDL for the actual pixel size after the state change.
                    int nw, nh;
                    get_window_size(&nw, &nh);
                    printf("Window size changed to %dx%d\n", nw, nh);
                    renderer_resize(nw, nh);
                    render();
                }
                update_win(get_frame_buffer());
                break;
            // case SDL_EVENT_MOUSE_MOTION:
            //     printf("Mouse is moving\n");
            //     break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                printf("Mouse button pressed\n");
                break;
            case SDL_EVENT_MOUSE_WHEEL:
                // event.wheel.y > 0 -> scroll up / away from user  -> forward
                // event.wheel.y < 0 -> scroll down / toward user   -> backward

                if(event.wheel.y > 0){
                    // printf("Scroll up (forward)\n");
                    move_camera(10*batch,MOV_FORWARD);
                }
                else if(event.wheel.y < 0){
                    // printf("Scroll down (backward)\n");
                    move_camera(10*batch,MOV_BACKWARD);
                }

                render();
                update_win(get_frame_buffer());
                break;
            case SDL_EVENT_KEY_DOWN:
                // for handling arrow keys press
                

                if(!event.key.repeat){
                       switch (event.key.key)
                {
                case SDLK_LEFT:
                    // call your camera / scene handler for LEFT here
                    // printf("Left Arrow key pressed\n");
                    move_camera(30*batch,MOV_LEFT);
                    break;
                case SDLK_RIGHT:
                    // call your camera / scene handler for RIGHT here
                    // printf("Right Arrow key pressed\n");
                    move_camera(30*batch,MOV_RIGHT);
                    break;
                case SDLK_UP:
                    // call your camera / scene handler for UP here
                    // printf("Up Arrow key pressed\n");
                    move_camera(30*batch,MOV_UP);
                    break;
                case SDLK_DOWN:
                    // call your camera / scene handler for DOWN here
                    // printf("Down Arrow key pressed\n");
                    move_camera(30*batch,MOV_DOWN);
                    break;
                }

                 render();
                 update_win(get_frame_buffer());
                }
               
                break;
            }
        }
        
    }
    
}


// What an untouched frame-buffer cell paints as, and what a partly transparent
// one is composited against. Named because it is now needed in two places.
#define BACKGROUND_ARGB 0xFFFFFFFFu

// A texel's alpha is real data, not padding: a base colour texture uses it to cut
// a leaf out of the quad it is drawn on. 37.7% of the eco house's atlas is fully
// transparent and another 13.2% is partial, so copying the packed word straight
// through paints every one of those as solid colour.
//
// The composite is done here rather than by handing SDL a blended texture,
// because SDL would blend the whole surface -- background cells included --
// against whatever RenderClear left, which is a different operation. Here the
// background is known and only the cells that need it pay for it.
//
// Straight (non-premultiplied) source-over, in sRGB space. Blending in sRGB is
// not photometrically right, but every other colour operation in this renderer
// is sRGB-naive too and matching them beats being correct in one place only.
static uint32_t blend_over_background(uint32_t argb){
uint32_t a=argb>>24;
if(a==0xFFu)return argb;                     // the overwhelmingly common case
if(a==0u)return BACKGROUND_ARGB;

uint32_t ia=255u-a;
uint32_t br=(BACKGROUND_ARGB>>16)&0xFFu;
uint32_t bg=(BACKGROUND_ARGB>>8)&0xFFu;
uint32_t bb=BACKGROUND_ARGB&0xFFu;
// +127 rounds to nearest rather than truncating, so a fully opaque-equivalent
// blend cannot come back one level dark
uint32_t r=(((argb>>16)&0xFFu)*a+br*ia+127u)/255u;
uint32_t g=(((argb>>8)&0xFFu)*a+bg*ia+127u)/255u;
uint32_t b=((argb&0xFFu)*a+bb*ia+127u)/255u;
// the result is opaque: it has already been flattened onto the background
return 0xFF000000u|(r<<16)|(g<<8)|b;
}

void update_win(uint64_t _Atomic *frame_buffer){
if(win==NULL){
    printf("No window to update\n");
    return;
}

int w,h;
get_window_size(&w,&h);

if(sdl_renderer==NULL){
    sdl_renderer=SDL_CreateRenderer(win,NULL);
    if(sdl_renderer==NULL){
        printf("Renderer creation failed: %s\n",SDL_GetError());
        abort();
    }
}

if(sdl_texture==NULL || tex_w!=w || tex_h!=h){
    if(sdl_texture!=NULL)SDL_DestroyTexture(sdl_texture);
    sdl_texture=SDL_CreateTexture(sdl_renderer,SDL_PIXELFORMAT_ARGB8888,SDL_TEXTUREACCESS_STREAMING,w,h);
    if(sdl_texture==NULL){
        printf("Texture creation failed: %s\n",SDL_GetError());
        abort();
    }
    tex_w=w;
    tex_h=h;
}

if(pixel_buffer==NULL || pb_w!=w || pb_h!=h){
    free(pixel_buffer);
    pixel_buffer=(uint32_t*)malloc((size_t)w*(size_t)h*sizeof(uint32_t));
    if(pixel_buffer==NULL){
        printf("Pixel buffer allocation failed\n");
        abort();
    }
    pb_w=w;
    pb_h=h;
}

// flatten the frame buffer into ARGB pixels for SDL.
// each cell packs depth in the high 32 bits and ARGB colour in the low 32.
// empty cells (0: never written by render()) paint as the background;
// occupied cells are composited over it by their own alpha.
size_t total=(size_t)w*(size_t)h;
for(size_t i=0;i<total;i++){
    uint64_t cell=atomic_load(&frame_buffer[i]);
    pixel_buffer[i]=cell!=0 ? blend_over_background((uint32_t)cell)
                            : BACKGROUND_ARGB;
}

SDL_UpdateTexture(sdl_texture,NULL,pixel_buffer,w*(int)sizeof(uint32_t));
SDL_RenderClear(sdl_renderer);
SDL_RenderTexture(sdl_renderer,sdl_texture,NULL,NULL);
SDL_RenderPresent(sdl_renderer);
}

void create_window(){    
// this method will set up your windows 
if(!SDL_WasInit(SDL_INIT_VIDEO)){
printf("Initialising subsystems from win...\n");
bool is_init= SDL_Init(SDL_INIT_VIDEO);
if(!is_init){
printf("Sub-system initialisation Failed: %s\n",SDL_GetError());    
abort();    
}

printf("subsystems Initialised\n");
}

printf("Creating a Window...\n");
win=SDL_CreateWindow("Renderer",1500,1000,SDL_WINDOW_RESIZABLE);

if(win==NULL){
    printf("Window Creation Failed: %s\n",SDL_GetError());
    abort();
}
printf("Windows Created\n");
}

