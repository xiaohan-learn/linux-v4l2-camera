/*
 * multi_camera.c —— V4L2 采集 + 多线程编码（真假双模式）
 *
 * 编译（本机假帧，默认）：
 *   gcc -Wall -Wextra -pthread multi_camera.c image_proc.c -o multi -ljpeg
 *   ./multi        → 5 张 th_*.jpg（假帧源，验证整条数据流）
 *
 * 编译（板子真帧）：
 *   gcc -Wall -Wextra -pthread -DFAKE_CAPTURE=0 multi_camera.c image_proc.c -o multi_real -ljpeg
 *   ./multi_real   → 5 张 th_*.jpg（UVC 摄像头真采集）
 *
 * 设计要点：
 *   - 帧源抽象成 acquire_frame/release_frame 两个接口，条件编译只在接口内部，循环体零 #if
 *   - 真模式的 fd/buffers 提升为文件级全局，供生产者/消费者线程共享同一设备句柄
 *   - 帧必须 memcpy 拷进队列自己的槽位，避免复用缓冲被下一帧覆盖
 *   - 消费者退出 break + 优雅退出（stop + 双 broadcast + join）
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <linux/videodev2.h>

#include "image_proc.h"

/* 1=本机假帧（默认），0=板子真采集；命令行 -DFAKE_CAPTURE=0 可覆盖 */
#ifndef FAKE_CAPTURE
#define FAKE_CAPTURE 1
#endif
#define DEV_NODE "/dev/video9"  /* 实测 UVC 摄像头节点（video0~6 是板载 RKISP，没接 MIPI 用不上） */
#define WIDTH 640
#define HEIGHT 480
#define JPEG_QUALITY 90
#define REQ_BUF_COUNT 4
#define CAPTURE_FRAMES 5
#define QUEUE_SIZE 4
#define PIXEL_FORMAT V4L2_PIX_FMT_YUYV

typedef struct{
    uint8_t *slot[QUEUE_SIZE];  /* 每槽一帧 YUYV 缓冲（预分配） */
    int size[QUEUE_SIZE];       /* 该槽实际写入字节数 */
    int in,out,count;           /* 生产者写位/消费者读位/当前有效帧数 */
    int stop;                   /* 全局停止标志，0 运行，1 停止 */
    pthread_mutex_t mutex;
    pthread_cond_t not_empty;   /* 队列有帧 → 唤醒消费者 */
    pthread_cond_t not_full;    /* 队列有空位 → 唤醒生产者 */
}frame_queue_t;
static frame_queue_t g_q;

/* 真帧源资源：提升成文件级全局，供生产者/消费者线程共享 */
static int gfd = -1;
static void *buffers[REQ_BUF_COUNT] = {0};
static unsigned int buf_len[REQ_BUF_COUNT] = {0};
static unsigned int actual_buf_cnt = 0;
static int real_w = 0, real_h = 0;

#if FAKE_CAPTURE
static uint8_t *g_fake_yuyv = NULL;   /* 假帧缓冲，初始化时 malloc */
#endif

/*
 * 取一帧：成功返回 0，失败 -1。
 * 帧数据指针和真实字节数通过出参交给调用方——调用方不关心帧从哪来。
 *  - fd：V4L2 摄像头设备文件句柄 /dev/videoX，真采集才用，假模式没用
    - void *buffers[]：MMAP 映射出来的缓冲区数组，V4L2 把内核帧缓存映射到用户态，真采集用
    - struct v4l2_buffer *buf：V4L2 的 buffer 结构体，和驱动交互
    - uint8_t **frame：出参，输出拿到的图像数据起始地址（二重指针，函数内部修改外部指针的值）
    - unsigned int *used：出参，输出这一帧图像有效字节数
 */
static int acquire_frame(int fd, void *buffers[], struct v4l2_buffer *buf,
                         int frame_no, uint8_t **frame, unsigned int *used)
{
#if FAKE_CAPTURE
    (void)fd;(void)buffers;(void)buf;                   /*假模式用不到，消 -Wextra 警告*/
    gen_test_frame(g_fake_yuyv,WIDTH,HEIGHT,frame_no);    /*把图生成到全局缓冲 g_fake_yuyv*/
    *frame=g_fake_yuyv;                                 /*把图像缓冲区地址传给调用方*/
    *used=(unsigned int)(WIDTH * HEIGHT *2);
    return 0;

    /*#else进入真实 V4L2 采集分支*/
#else
    (void)frame_no;
    memset(buf, 0, sizeof(*buf));
    buf->type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf->memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_DQBUF, buf) < 0) {
        perror("VIDIOC_DQBUF");
        return -1;
    }
    *frame = (uint8_t *)buffers[buf->index];
    *used  = (unsigned int)buf->bytesused;
    return 0;
#endif
}

/* 归还帧：真模式 QBUF 把缓冲还给内核；假模式是自己的内存，空操作。
 - fd：摄像头句柄
 - buf：刚才 DQBUF 拿到的 buffer 结构体
 */
static void release_frame(int fd, struct v4l2_buffer *buf)
{
#if FAKE_CAPTURE
    (void)fd; (void)buf;    /*假模式：无需归还*/

    /*真采集分支*/
#else
    if (ioctl(fd, VIDIOC_QBUF, buf) < 0) {
        perror("VIDIOC_QBUF");
    }
#endif
}

/* 环形队列初始化：4 槽预分配一次，循环里绝不 malloc */
static void queue_init(void)
{
    size_t frame_sz = (size_t)WIDTH * HEIGHT * 2;
    for (int i = 0; i < QUEUE_SIZE; i++) {
        g_q.slot[i] = malloc(frame_sz);     /*预分配内存*/
        if (!g_q.slot[i]) { 
            perror("frame malloc"); 
            return; 
        }
    }
    g_q.count = 0; g_q.in = 0; g_q.out = 0; g_q.stop = 0;
    pthread_mutex_init(&g_q.mutex, NULL);
    pthread_cond_init(&g_q.not_empty, NULL);
    pthread_cond_init(&g_q.not_full, NULL);
}

/*队列销毁*/
static void queue_destroy(void)
{
    for (int i = 0; i < QUEUE_SIZE; i++) {
        free(g_q.slot[i]);
    }
    pthread_mutex_destroy(&g_q.mutex);
    pthread_cond_destroy(&g_q.not_empty);
    pthread_cond_destroy(&g_q.not_full);
}

/* 生产者：采集帧 → memcpy 拷进队列槽位 → 唤醒消费者 */
static void *producer(void *arg)
{
    (void)arg;
    int ret;
    /*循环取 V4L2 一帧*/
    for(int i =0;i<CAPTURE_FRAMES;i++){
        uint8_t *frame=NULL;     /*接收V4L2 驱动缓冲区的起始地址,用完要 release_frame还给驱动*/
        unsigned int used=0;     /*当前这一帧有效数据字节长度*/
        struct v4l2_buffer buf;
        memset(&buf,0,sizeof(buf));

        /* 传全局真值 gfd/buffers——真模式能用，假模式被 (void) 忽略 */
        if (acquire_frame(gfd, buffers, &buf, i, &frame, &used) < 0) break;

        /*拿队列锁，队列满就 while wait (not_full)*/
        ret = pthread_mutex_lock(&g_q.mutex);
        if (ret != 0) { 
            fprintf(stderr, "producer lock error\n"); 
            return NULL; 
        }

        while (g_q.count >= QUEUE_SIZE && !g_q.stop) {
            ret = pthread_cond_wait(&g_q.not_full, &g_q.mutex);
            if (ret != 0) { 
                fprintf(stderr, "producer wait error\n"); 
                return NULL; 
            }
        }
        /*收到停止标记就退出*/
        if (g_q.stop) {
            pthread_mutex_unlock(&g_q.mutex);
            break;
        }

        /*把图像 memcpy 拷贝进环形队列槽，移动 in 指针、计数 + 1*/
        memcpy(g_q.slot[g_q.in], frame, used);
        g_q.size[g_q.in] = used;
        g_q.in = (g_q.in + 1) % QUEUE_SIZE;
        g_q.count++;

        /*signal 唤醒消费者（not_empty），解锁*/
        ret = pthread_cond_signal(&g_q.not_empty);
        if (ret != 0) { 
            fprintf(stderr, "producer signal error\n"); 
            return NULL; 
        }
        ret = pthread_mutex_unlock(&g_q.mutex);
        if (ret != 0) { 
            fprintf(stderr, "producer unlock error\n"); 
            return NULL; 
        }
        release_frame(gfd, &buf);   /* 真模式 QBUF 归还；假模式空操作 */
    }

    /* 采集完成：置 stop + 双 broadcast，唤醒消费者收尾 */
    ret = pthread_mutex_lock(&g_q.mutex);
    if (ret != 0) { fprintf(stderr, "producer lock error\n"); return NULL; }
    g_q.stop = 1;
    ret=pthread_cond_broadcast(&g_q.not_empty);
    if(ret!=0){
        fprintf(stderr,"producer empty broadcast error");  return NULL;
    }
    ret=pthread_cond_broadcast(&g_q.not_full);
    if(ret!=0){
        fprintf(stderr,"producer full broadcast error");  return NULL;
    }
    ret=pthread_mutex_unlock(&g_q.mutex);
    if(ret!=0){
        fprintf(stderr,"producer unlock error");  return NULL;
    }
    return NULL;
}

/* 消费者：取帧 → 解锁后再编码存图（持锁=串行） */
static void *consumer(void *arg)
{
    (void)arg;
    int ret;
    int n=0;        /*文件序号计数器*/
    size_t rgb_sz=(size_t)(WIDTH * HEIGHT *3);
    uint8_t *rgb=malloc(rgb_sz);    /*提前分配一块 RGB 缓存*/
    if(!rgb){
        perror("rgb malloc");
        return NULL;
    }

    /*死循环，持续消费帧；退出依靠内部 break（stop 标记 + 队列为空）*/
    while(1){
        uint8_t *frame;
        /*拿队列锁，队列空就 while wait (not_empty)*/
        ret=pthread_mutex_lock(&g_q.mutex);
        if(ret!=0){
            fprintf(stderr,"consumer lock error");  return NULL;
        }

        while(g_q.count==0 && !g_q.stop){
            ret=pthread_cond_wait(&g_q.not_empty,&g_q.mutex);
            if(ret!=0){
                fprintf(stderr,"consumer wait error");  return NULL;
            }
        }
        if(g_q.count==0 && g_q.stop){
            ret=pthread_mutex_unlock(&g_q.mutex);
            if(ret!=0){
                fprintf(stderr,"consumer unlock error");  return NULL;
            }
            break;
        }

        /*拿到帧、移动读指针、计数减一*/
        frame=g_q.slot[g_q.out];
        g_q.out=(g_q.out+1)%QUEUE_SIZE;
        g_q.count--;

        /*唤醒生产者、解锁*/
        ret=pthread_cond_signal(&g_q.not_full);
        if(ret!=0){
            fprintf(stderr,"consumer signal error");  return NULL;
        }
        ret=pthread_mutex_unlock(&g_q.mutex);
        if(ret!=0){
            fprintf(stderr,"consumer unlock error");  return NULL;
        }

        /* 解锁后再做 jpeg 编码——不持锁，才能真并行 */
        yuyv_to_rgb(frame, rgb, WIDTH, HEIGHT);
        char name[32];
        snprintf(name, sizeof(name), "th_%02d.jpg", n++);
        if (write_jpeg(name, rgb, WIDTH, HEIGHT, JPEG_QUALITY) == 0)
            printf("saved %s\n", name);
    }
    /*收到停止且队列空，释放 rgb 缓存，线程退出*/
    free(rgb);
    return NULL;
}

int main(void)
{
    int fd = -1;
    int stream_on = 0;
    int ret = 1;
    pthread_t pid, cid;

#if !FAKE_CAPTURE
    /* ========== 真模式：V4L2 八步初始化 ========== */
    printf("[step 1] open %s...\n", DEV_NODE);
    fd = open(DEV_NODE, O_RDWR);
    if (fd < 0) { 
        perror("open"); 
        goto cleanup; 
    }
    gfd = fd;                       /* 提升成全局，生产者消费者共享 */

    printf("[step 2] VIDIOC_QUERYCAP...\n");
    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) { 
        perror("VIDIOC_QUERYCAP"); 
        goto cleanup; 
    }
    if (!(cap.capabilities & V4L2_CAP_VIDEO_CAPTURE)) {
        fprintf(stderr, "error: not a video capture device\n"); 
        goto cleanup;
    }
    if (!(cap.capabilities & V4L2_CAP_STREAMING)) {
        fprintf(stderr, "error: no streaming support\n"); 
        goto cleanup;
    }

    printf("[step 3] VIDIOC_S_FMT...\n");
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = WIDTH;
    fmt.fmt.pix.height = HEIGHT;
    fmt.fmt.pix.pixelformat = PIXEL_FORMAT;
    fmt.fmt.pix.field = V4L2_FIELD_ANY;
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) { 
        perror("VIDIOC_S_FMT"); 
        goto cleanup; 
    }
    real_w = fmt.fmt.pix.width;
    real_h = fmt.fmt.pix.height;
    printf("real format: %d*%d, pixelformat=0x%08x\n", real_w, real_h, fmt.fmt.pix.pixelformat);
    if (fmt.fmt.pix.pixelformat != PIXEL_FORMAT) {
        fprintf(stderr, "error: device does not support YUYV\n"); 
        goto cleanup;
    }

    printf("[step 4] VIDIOC_REQBUFS...\n");
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = REQ_BUF_COUNT;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) { 
        perror("VIDIOC_REQBUFS"); 
        goto cleanup; 
    }
    if (req.count < 2) { 
        fprintf(stderr, "error: insufficient buffers\n"); 
        goto cleanup; 
    }
    actual_buf_cnt = req.count;
    printf("got %u kernel buffers\n", actual_buf_cnt);

    printf("[step 5] VIDIOC_QUERYBUF + mmap...\n");
    for (unsigned int i = 0; i < actual_buf_cnt; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) { 
            perror("VIDIOC_QUERYBUF"); 
            goto cleanup; 
        }
        buffers[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (buffers[i] == MAP_FAILED) { 
            perror("mmap"); 
            goto cleanup; 
        }
        buf_len[i] = buf.length;
        printf("buffer %u: offset=0x%08lx, length=%u\n", i,
               (unsigned long)buf.m.offset, buf_len[i]);
    }

    printf("[step 6] VIDIOC_QBUF (all)...\n");
    for (unsigned int i = 0; i < actual_buf_cnt; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) { 
            perror("VIDIOC_QBUF"); 
            goto cleanup; 
        }
    }

    printf("[step 7] VIDIOC_STREAMON...\n");
    enum v4l2_buf_type ty = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &ty) < 0) { 
        perror("VIDIOC_STREAMON"); 
        goto cleanup; 
    }
    stream_on = 1;

#else
    /* ========== 假模式：不碰设备，只设尺寸 + 分配假帧缓冲 ========== */
    real_w = WIDTH;
    real_h = HEIGHT;
    g_fake_yuyv = malloc((size_t)WIDTH * HEIGHT * 2);
    if (!g_fake_yuyv) { 
        perror("fake yuyv malloc"); 
        return 1; 
    }
#endif

    /* ========== 两种模式共用：线程 + 队列 ========== */
    queue_init();
    printf("[step 8] capture loop, %d frames...\n", CAPTURE_FRAMES);

    ret = pthread_create(&pid, NULL, producer, NULL);
    if (ret != 0) { 
        fprintf(stderr, "producer create error\n"); 
        return 1; 
    }
    ret = pthread_create(&cid, NULL, consumer, NULL);
    if (ret != 0) { 
        fprintf(stderr, "consumer create error\n"); 
        return 1; 
    }
    ret=pthread_join(pid,NULL);
    if(ret!=0){
        fprintf(stderr,"producer join error");
        return 1;
    }
    ret=pthread_join(cid,NULL);
    if(ret!=0){
        fprintf(stderr,"consumer join error");
        return 1;
    }

    queue_destroy();
    ret = 0;
    printf("all frames captured successfully\n");
    /* ========== 统一资源释放（成功/失败都会走到这里） ========== */
cleanup:
    if (fd >= 0 && stream_on) {
        enum v4l2_buf_type ty = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(fd, VIDIOC_STREAMOFF, &ty) < 0) {
            perror("VIDIOC_STREAMOFF");
        }
    }
    for (unsigned int i = 0; i < actual_buf_cnt; i++) {
        if (buffers[i] && buffers[i] != MAP_FAILED){
            munmap(buffers[i], buf_len[i]);
        }
    }
    if (fd >= 0) close(fd);
#if FAKE_CAPTURE
    free(g_fake_yuyv);
#endif
    return ret ? 1 : 0;
}
