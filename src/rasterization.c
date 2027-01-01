#include "rasterization.h"
#include "renderer.h"
#include "projection.h"
#include "wireframe.h"
#include "utils.h"
#include "interpolation.h"
#include "math.h"

// How far in front of the camera the near plane sits, in world units. The
// perspective divide is only meaningful in front of the camera: at depth 0 it
// is undefined, and behind the camera it flips the sign of the offset, so
// geometry projects inverted instead of disappearing.
#define NEAR_PLANE_MARGIN 1.0

// How many triangles a worker takes from the shared counter in one atomic add.
// Big enough that the counter is rarely contended, small enough that the last
// chunk of a frame is short when the other threads are already done.
#define TRIANGLES_PER_CLAIM 100

// Walk t of the way from a to b, in world space and in colour.
static Vectex lerp_vectex(Vectex a, Vectex b, double t)
{
    if (t < 0.0)
        t = 0.0;
    if (t > 1.0)
        t = 1.0;
    Vectex out;
    out.x = a.x + (b.x - a.x) * t;
    out.y = a.y + (b.y - a.y) * t;
    out.z = a.z + (b.z - a.z) * t;
    out.u = a.u + (b.u - a.u) * t;
    out.v = a.v + (b.v - a.v) * t;

    // reuse the per-channel lerp rather than blending the packed word, which
    // would carry bits between channels. 1000 steps is far finer than 8 bits.
    out.colour = interpolate_colour(a.colour, b.colour, 1000, (size_t)(t * 1000.0 + 0.5));
    return out;
}

// Clip a triangle against the near plane. Writes up to 2(max) replacement triangles
// into out argument of the function and returns how many triangles were written: 0 when the triangle is wholly behind the
// plane, 1 when it is wholly in front (unchanged) or only one corner survives,
// 2 when two corners survive and the remainder is a quad.
static uint8_t clip_triangle_near(Vectex tri[3], Vectex out[2][3], const Camera *cam)
{
    double plane_z = cam->z + NEAR_PLANE_MARGIN;

    Vectex inside[3], outside[3];
    uint8_t inside_n = 0, outside_n = 0;
    // checking which vertex of the triangle is inside the near plane or outside it
    for (uint8_t i = 0; i < 3; i++)
    {
        if (tri[i].z >= plane_z)
            inside[inside_n++] = tri[i];
        else
            outside[outside_n++] = tri[i];
    }

    if (inside_n == 0)
        return 0;
    if (inside_n == 3)
    {
        out[0][0] = tri[0];
        out[0][1] = tri[1];
        out[0][2] = tri[2];
        return 1;
    }

// where along in->out the edge crosses the plane. the two points sit on
// opposite sides, so the denominator is never zero and t lands in [0,1].
#define CROSS_T(in_v, out_v) ((plane_z - (in_v).z) / ((out_v).z - (in_v).z))

    if (inside_n == 1)
    {
        // one corner survives: what is left is a smaller triangle.
        out[0][0] = inside[0];
        out[0][1] = lerp_vectex(inside[0], outside[0], CROSS_T(inside[0], outside[0]));
        out[0][2] = lerp_vectex(inside[0], outside[1], CROSS_T(inside[0], outside[1]));
        return 1;
    }

    // two corners survive: what is left is the quad (inside0, inside1, cross1,
    // cross0). split it on the inside1..cross0 diagonal.
    Vectex cross0 = lerp_vectex(inside[0], outside[0], CROSS_T(inside[0], outside[0]));
    Vectex cross1 = lerp_vectex(inside[1], outside[0], CROSS_T(inside[1], outside[0]));
#undef CROSS_T

    out[0][0] = inside[0];
    out[0][1] = inside[1];
    out[0][2] = cross0;

    out[1][0] = inside[1];
    out[1][1] = cross1;
    out[1][2] = cross0;
    return 2;
}

bool is_vectex_visible(Vectex point, PixelCord *pxcord_p, const Camera *cam)
{
    bool is_z_in_view = point.z <= cam->z_end;
    if (!is_z_in_view)
    {
        // write the flag even on the early out. callers read it back off the
        // PixelCord afterwards, and leaving it untouched hands them whatever
        // happened to be on the stack.
        (*pxcord_p).is_visible = false;
        return false;
    }

    double y_center = cam->y + (cam->y_end - cam->y) / 2;
    double y_offset = (screen_hieght / 2) * (point.z - cam->z) / cam->focal_l;

    double x_center = cam->x + (cam->x_end - cam->x) / 2;
    double x_offset = (screen_width / 2) * (point.z - cam->z) / cam->focal_l;

    bool is_x_in_view = point.x >= (x_center - x_offset) && point.x < (x_center + x_offset);
    bool is_y_in_view = point.y >= (y_center - y_offset) && point.y < (y_center + y_offset);

    (*pxcord_p).is_visible = is_x_in_view && is_y_in_view;

    return (*pxcord_p).is_visible;
}

// Pack px into one 64-bit cell (depth bits high, colour low) and publish it,
// but only if the cell still holds `expected`.
static bool store_pixel(uint64_t _Atomic *cell, PixelCord px, uint64_t expected)
{
    uint64_t stored=0;
    uint64_t z=0;
    memcpy(&z,&px.z,sizeof(float));
    z=z<<32;
    stored=stored ^ z;
    stored=stored ^ ((uint64_t)px.colour);
    
    return atomic_compare_exchange_strong(cell, &expected, stored);
}


static void edge_func(PixelCord triangle[3],Object *obj,const Camera *cam){

    // the depth range a pixel must fall in. read once per triangle instead of
    // going through the camera pointer for every pixel.
    const double cam_z=cam->z;
    const double cam_z_end=cam->z_end;

    //calculate area of traingle and if is 0 we skip this triangle
    PixelCord v= (PixelCord) {.px=triangle[1].px-triangle[0].px,
                .py=triangle[1].py-triangle[0].py};
    PixelCord v0= (PixelCord) {.px=triangle[2].px-triangle[0].px,
                .py=triangle[2].py-triangle[0].py};
    bool area_is_positive=true;


    float total_area= (v.px*v0.py)-(v0.px*v.py);
    if(total_area==0.0)return;
    else if(total_area<0)area_is_positive=false;


    _Atomic uint64_t (*frame_buffer)[screen_width] = ( _Atomic uint64_t (*)[screen_width])get_frame_buffer();
    size_t w = (*obj).texture_width;

    uint32_t (*texture)[w] = (uint32_t (*)[w])(*obj).texture;

    //creating all edges
    PixelCord e1[3]={triangle[0],triangle[1]};
    PixelCord e2[3]={triangle[1],triangle[2]};
    PixelCord e3[3]={triangle[2],triangle[0]};

    PixelCord* current_edge=e1;

    int ch_area_x[3]={};
    int ch_area_y[3]={};
    int start_area[3]={};

    
    int rec_w_start=triangle[0].px;
    int rec_w_end=triangle[0].px;
    int rec_h_start=triangle[0].py;
    int rec_h_end=triangle[0].py;


    //creating rectangle boundary of triangle
    for (size_t i = 1; i < 3; i++)
    {
       
        rec_w_start=  triangle[i].px<rec_w_start?triangle[i].px:rec_w_start;
        rec_w_end=  triangle[i].px>rec_w_end?triangle[i].px:rec_w_end;
        rec_h_start=  triangle[i].py<rec_h_start?triangle[i].py:rec_h_start;
        rec_h_end=  triangle[i].py>rec_h_end?triangle[i].py:rec_h_end;
        
    }
    
    // //clamping boundary to screen
    rec_h_start= 0>rec_h_start?0:rec_h_start;
    rec_h_end= screen_hieght<=rec_h_end?screen_hieght-1:rec_h_end;
    rec_w_start= 0>rec_w_start?0:rec_w_start;
    rec_w_end= screen_width<=rec_w_end?screen_width-1:rec_w_end;

    if(rec_h_start>screen_hieght || rec_w_start>screen_width)return;



    for (size_t i = 0; i < 3; i++)
    {
     if(i!=0) current_edge= i==1?e2:e3;

     PixelCord v1=(PixelCord) {.px=current_edge[1].px-current_edge[0].px,
                .py=current_edge[1].py-current_edge[0].py}; 
     
     PixelCord v2=(PixelCord) {.px=rec_w_start-current_edge[0].px,
                .py=rec_h_start-current_edge[0].py};    
     start_area[i]=(v1.px*v2.py)-(v2.px*v1.py);                   
      
     ch_area_x[i]=((v1.px*v2.py)-((v2.px+1)*v1.py))-start_area[i];   
     ch_area_y[i]=((v1.px*(v2.py+1))-(v2.px*v1.py))-start_area[i];          
    }



    for (int rec_y = rec_h_start; rec_y <= rec_h_end; rec_y++)
    {
        
            int64_t area_l[3]={start_area[0],start_area[1],start_area[2]};


            for (int rec_x = rec_w_start; rec_x <= rec_w_end; rec_x++){
            PixelCord test_pixel=(PixelCord) {.px=rec_x,.py=rec_y}; 

            bool is_test_pixel_in=true;
            float weight[3]={};
            
            // checking if test_pixel is in triangle
        
            is_test_pixel_in=(area_is_positive && (area_l[0] | area_l[1] | area_l[2]) > 0 ) || ((!area_is_positive) && (-area_l[0] | -area_l[1] | -area_l[2]) > 0);

               
                
            if(is_test_pixel_in){
                
                weight[0]=area_l[0]/total_area;
                weight[1]=area_l[1]/total_area;
                weight[2]=area_l[2]/total_area;
                test_pixel.z=(weight[0]*(e2[1].z)) +(weight[1]*(e1[0].z)) +(weight[2]*(e1[1].z));
                test_pixel.u=(weight[0]*(e2[1].u)) +(weight[1]*(e1[0].u)) +(weight[2]*(e1[1].u));
                test_pixel.v=(weight[0]*(e2[1].v)) +(weight[1]*(e1[0].v)) +(weight[2]*(e1[1].v));
                

                
                if (test_pixel.z >= cam_z && test_pixel.z <= cam_z_end){

                        uint64_t existing = atomic_load(&frame_buffer[(uint64_t)test_pixel.py][(uint64_t)test_pixel.px]);
                        uint32_t wrong_data=(uint32_t)(existing>>32);
                        float existing_depth=0.0f;
                        memcpy(&existing_depth,&wrong_data,sizeof(wrong_data));
                        size_t f_row = (size_t)((*obj).texture_height * test_pixel.v);
                        size_t f_col = (size_t)((*obj).texture_width * test_pixel.u);


                        // z-buffer test: only overwrite if this pixel is closer to the get_camera_pos().
                        // a NULL cell has nothing drawn in it yet, so anything wins.
                        bool is_update_correct = false;
                        while (!is_update_correct)
                        {
                            if (!(existing != 0 && existing_depth < test_pixel.z)){
                            test_pixel.colour = texture[f_row][f_col];
                            is_update_correct = store_pixel(&frame_buffer[(uint64_t)test_pixel.py][(uint64_t)test_pixel.px], test_pixel, existing);
                            }

                            else break;    
                            if (!is_update_correct){
                                existing = atomic_load(&frame_buffer[(uint64_t)test_pixel.py][(uint64_t)test_pixel.px]);
                                wrong_data=(uint32_t)(existing>>32);
                                memcpy(&existing_depth,&wrong_data,sizeof(wrong_data));
                            }
                        }
                }



                
            }


             // updating area list since x is about to change changing
                for (size_t a = 0; a < 3; a++)
                {
                    area_l[a]+=ch_area_x[a];
                }



            }


            // updating start area since y is changing 
            for (size_t i = 0; i < 3; i++)
            {
                start_area[i]+=ch_area_y[i];
            }
            

    }
    



}


static void rasterizer(Vectex source_triangle[3], Object *obj, const Camera *cam)
{
    // clip against the near plane before projecting. a vertex at or behind the
    // get_camera_pos() has no meaningful projection, so it has to be replaced by the point
    // where its edges cross the plane — one triangle can come back as two.
    Vectex clipped[2][3];
    uint8_t clipped_count = clip_triangle_near(source_triangle, clipped, cam);
    for (uint8_t clip_i = 0; clip_i < clipped_count; clip_i++)
    {
        Vectex triangle[3] = {clipped[clip_i][0], clipped[clip_i][1], clipped[clip_i][2]};
        

        // screen-space versions of the 3 world-space vertices above.
        PixelCord triangle_proj[3] = {0};
        

        // early frustum cull: if no vertex is visible, no pixel of this triangle can
        // be. call all three unconditionally — || would short-circuit on the first
        // true and leave the other two triangle_proj slots unwritten.
        bool is_v0_visible = is_vectex_visible(triangle[0], triangle_proj + 0, cam);
        bool is_v1_visible = is_vectex_visible(triangle[1], triangle_proj + 1, cam);
        bool is_v2_visible = is_vectex_visible(triangle[2], triangle_proj + 2, cam);
        if (!(is_v0_visible || is_v1_visible || is_v2_visible))
            continue;

       
        // project each vertex 
        for (size_t edge_a = 0; edge_a <= 2; edge_a++)
        {
                Vectex v1 = triangle[edge_a];
                triangle_proj[edge_a] = (PixelCord){.z = v1.z, .u = v1.u, .v = v1.v, .is_visible = triangle_proj[edge_a].is_visible};
                triangle_proj[edge_a].px = perspective_projection(v1.x, v1.z, cam->z, cam->focal_l, cam->x, cam->x_end, screen_width);
                triangle_proj[edge_a].py = perspective_projection(v1.y, v1.z, cam->z, cam->focal_l, cam->y, cam->y_end, screen_hieght);

        }

        edge_func(triangle_proj,obj,cam);

    }
}

void *rasterization_worker(void *args)
{
    (void)args; // render() passes each thread's index; nothing reads it yet

    // the camera does not move while a frame renders (move_camera runs on the
    // main thread between render() calls), so one lookup per thread is enough.
    const Camera *cam = get_camera_pos();

    size_t obj_end_idx_tracker = 0;
    Object obj;

    // claim TRIANGLES_PER_CLAIM triangles per atomic add instead of one, so the
    // threads touch the shared counter ~100x less often. triangle_tracker counts
    // connector indices, hence the 3*.
    size_t chunk_start = atomic_fetch_add(&triangle_tracker, 3 * TRIANGLES_PER_CLAIM);

    while (chunk_start < connector_pool_len)
    {
        // the last chunk of the pool can be shorter than a full claim
        size_t chunk_end = chunk_start + 3 * TRIANGLES_PER_CLAIM;
        if (chunk_end > connector_pool_len)
            chunk_end = connector_pool_len;

        for (size_t current_triangle_pointer = chunk_start; current_triangle_pointer < chunk_end; current_triangle_pointer += 3)
        {
            // looked up per triangle, not per chunk: a chunk can straddle two objects.
            // the tracker only ever moves forward, which holds because each thread's
            // chunks come out of the atomic add in increasing order.
            for (size_t i = 0; i < get_objects_len(); i++)
            {
                if (!(current_triangle_pointer < obj_end_idx[obj_end_idx_tracker]))
                    obj_end_idx_tracker++;
                else
                    break;
            }

            obj = *get_current_object(obj_end_idx_tracker);

            // fixed offsets rather than ++ inside the initializer: C leaves the order
            // in which initializer expressions are evaluated unspecified, so the
            // vertex order (and the winding) was not guaranteed.
            Vectex triangle[3] = {obj.vertices[connector_pool[current_triangle_pointer]],
                                  obj.vertices[connector_pool[current_triangle_pointer + 1]],
                                  obj.vertices[connector_pool[current_triangle_pointer + 2]]};
            rasterizer(triangle, &obj, cam);
        }

        chunk_start = atomic_fetch_add(&triangle_tracker, 3 * TRIANGLES_PER_CLAIM);
    }
}