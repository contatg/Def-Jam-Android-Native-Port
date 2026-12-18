/* Preserve the guest's LOAD semantics across the two passes.
 * cmd_up runs before the entire draw command buffer. The midpoint fence
 * completes before replay, so no CPU readback or extra wait is needed.
 * Like the main target, these images live for the device lifetime. */
typedef struct {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    int failed, used, readable;
} PoseSnapshot;
static PoseSnapshot snapshotColor, snapshotDepth;
static int poseDepthTransfer;
#define POSE_TRANSFER (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
#define POSE_DS (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
static int snapshot_alloc(PoseSnapshot *s,int depth){
    if(s->failed)return 0;
    if(s->image)return 1;
    if(image_make(s_alloc_w25,s_alloc_h25,depth?vk.depth_fmt:VK_FORMAT_R8G8B8A8_UNORM,
       POSE_TRANSFER|(depth?VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT:VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
       depth?POSE_DS:VK_IMAGE_ASPECT_COLOR_BIT,&s->image,&s->memory,&s->view))return 1;
    if(s->view)vkDestroyImageView(vk.dev,s->view,NULL);
    if(s->image)vkDestroyImage(vk.dev,s->image,NULL);
    if(s->memory)vkFreeMemory(vk.dev,s->memory,NULL);
    memset(s,0,sizeof *s);s->failed=1;
    return 0;
}
static void snapshot_copy(VkCommandBuffer cb,VkImage target,PoseSnapshot *snapshot,
                          unsigned bits,int restore){
    VkImage temp=snapshot->image;
    int depth=(bits&POSE_DS)!=0;
    VkImageAspectFlags aspects=depth?POSE_DS:VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout attachment=depth?VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
                                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkImageLayout src=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,dst=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    image_layout(cb,target,aspects,attachment,restore?dst:src);
    /* Multiple video samples restore the same snapshot. It stays in SRC
     * after the first restore, until the next save. */
    if(!restore || !snapshot->readable)
        image_layout(cb,temp,aspects,snapshot->used?(snapshot->readable?src:dst):VK_IMAGE_LAYOUT_UNDEFINED,restore?src:dst);
    snapshot->used=1;snapshot->readable=restore!=0;
    VkImageCopy regions[2]={0};
    unsigned count=0;
    for(unsigned bit=1;bit<=VK_IMAGE_ASPECT_STENCIL_BIT;bit<<=1)if(bits&bit){
        VkImageCopy *r=&regions[count++];
        r->srcSubresource.aspectMask=bit;r->srcSubresource.layerCount=1;
        r->dstSubresource=r->srcSubresource;
        r->extent.width=vk.tw;r->extent.height=vk.th;r->extent.depth=1;
    }
    vkCmdCopyImage(cb,restore?temp:target,src,restore?target:temp,dst,count,regions);
    image_layout(cb,target,aspects,restore?dst:src,attachment);

}
static int pose_snapshot(unsigned mask,int restore){
    if(!mask)return 1;
    if((mask&POSE_DS)&&(!poseDepthTransfer||!snapshot_alloc(&snapshotDepth,1)))return 0;
    if((mask&VK_IMAGE_ASPECT_COLOR_BIT)&&!snapshot_alloc(&snapshotColor,0))return 0;
    if(mask&VK_IMAGE_ASPECT_COLOR_BIT)
        snapshot_copy(vk.cmd_up,vk.color,&snapshotColor,VK_IMAGE_ASPECT_COLOR_BIT,restore);
    if(mask&POSE_DS)snapshot_copy(vk.cmd_up,vk.depth,&snapshotDepth,mask&POSE_DS,restore);
    return 1;
}
