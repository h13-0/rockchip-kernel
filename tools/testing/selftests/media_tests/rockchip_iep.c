// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/videodev2.h>
#include <poll.h>

#define check(x)                                                        \
	do {                                                            \
		if (!(x)) {                                             \
			fprintf(stderr, "%s:%d: %s failed\n", __FILE__, \
				__LINE__, #x);                          \
			exit(EXIT_FAILURE);                             \
		}                                                       \
	} while (0)

static int W = 640, H = 480, Y, N, bff;
static unsigned char *maps[3][6];
static unsigned int lengths[3][6];
static int fd;

static void finish(void)
{
	int t, i;

	check(close(fd) == 0);
	for (t = 0; t < 3; t++)
		for (i = 0; i < 6; i++)
			if (lengths[t][i])
				check(munmap(maps[t][i], lengths[t][i]) == 0);
}

static void setup(enum v4l2_buf_type t, int count)
{
	int out = t == V4L2_BUF_TYPE_VIDEO_OUTPUT;
	struct v4l2_format f = { .type = t };

	f.fmt.pix = (struct v4l2_pix_format){
		.width = W,
		.height = H,
		.pixelformat = V4L2_PIX_FMT_NV12,
		.field = out ? (bff ? V4L2_FIELD_INTERLACED_BT :
				      V4L2_FIELD_INTERLACED_TB) :
			       V4L2_FIELD_NONE
	};
	check(ioctl(fd, VIDIOC_S_FMT, &f) == 0);
	check(f.fmt.pix.width == (unsigned int)W &&
	      f.fmt.pix.height == (unsigned int)H &&
	      f.fmt.pix.sizeimage == (unsigned int)N);
	struct v4l2_requestbuffers r = { .type = t,
					 .count = count,
					 .memory = V4L2_MEMORY_MMAP };
	check(ioctl(fd, VIDIOC_REQBUFS, &r) == 0 && r.count >= (unsigned int)count);
	for (int i = 0; i < count; i++) {
		struct v4l2_buffer b = { .type = t,
					 .index = i,
					 .memory = r.memory };
		check(ioctl(fd, VIDIOC_QUERYBUF, &b) == 0 &&
		      b.length >= (unsigned int)N);
		unsigned char *p = maps[t][i] =
			mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED,
			     fd, b.m.offset);
		check(p != MAP_FAILED);
		lengths[t][i] = b.length;
		if (out) {
			for (int y = 0; y < H; y++)
				memset(p + y * W, (y & 1 ? 95 : 40) + i * 25,
				       W);
			memset(p + Y, 128, N - Y);
			b.field = f.fmt.pix.field;
			b.bytesused = N;
			b.timestamp.tv_sec = 20 + i;
		} else
			memset(p, 0, N);
		check(ioctl(fd, VIDIOC_QBUF, &b) == 0);
	}
}

int main(int argc, char **argv)
{
	if (argc == 1) {
		puts("SKIP: supply an IEP video node [capture|output|release]");
		return 4;
	}
	check(argc == 2 || (argc == 3 && (!strcmp(argv[2], "capture") ||
					  !strcmp(argv[2], "output") ||
					  !strcmp(argv[2], "release"))));
	setbuf(stdout, NULL);
	if (getenv("HD")) {
		W = 1920;
		H = 1088;
	}
	Y = W * H;
	N = Y * 3 / 2;
	bff = getenv("BT") != NULL;
	fd = open(argv[1], O_RDWR | O_NONBLOCK);
	check(fd >= 0);
	struct v4l2_capability cap = { 0 };

	check(!ioctl(fd, VIDIOC_QUERYCAP, &cap));
	printf("%s %s\n", cap.driver, cap.card);
	check(strstr((char *)cap.driver, "iep") ||
	      strstr((char *)cap.card, "iep"));
	enum v4l2_buf_type out = V4L2_BUF_TYPE_VIDEO_OUTPUT,
			   in = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	setup(out, 3);
	setup(in, 6);
	check(!ioctl(fd, VIDIOC_STREAMON, &in));
	check(!ioctl(fd, VIDIOC_STREAMON, &out));
	if (getenv("HOLD")) {
		puts("stream started");
		usleep(atoi(getenv("HOLD")));
	}
	if (argc == 3) {
		if (!strcmp(argv[2], "release")) {
			usleep(500);
			finish();
			puts("release returned normally");
			return 0;
		}
		if (!strcmp(argv[2], "capture")) {
			usleep(500);
			check(!ioctl(fd, VIDIOC_STREAMOFF, &in));
			check(!ioctl(fd, VIDIOC_STREAMOFF, &out));
		} else {
			check(!ioctl(fd, VIDIOC_STREAMOFF, &out));
			check(!ioctl(fd, VIDIOC_STREAMOFF, &in));
		}
		finish();
		printf("%s STREAMOFF returned normally\n", argv[2]);
		return 0;
	}
	int bad = 0;

	for (int i = 0; i < 6; i++) {
		struct pollfd p = { .fd = fd, .events = POLLIN };

		check(poll(&p, 1, 4000) > 0);
		struct v4l2_buffer b = { .type = in,
					 .memory = V4L2_MEMORY_MMAP };
		check(!ioctl(fd, VIDIOC_DQBUF, &b));
		check(!(b.flags & V4L2_BUF_FLAG_ERROR) && b.index < 6 &&
		      b.bytesused == (unsigned int)N);
		int mean = 0;

		for (int k = 0; k < Y; k++)
			mean += maps[in][b.index][k];
		mean /= Y;
		printf("frame=%u bytes=%u mean_Y=%d\n", b.sequence, b.bytesused,
		       mean);
		printf("field=%d time=%ld seq=%u expected=%d\n", b.field,
		       b.timestamp.tv_sec, b.sequence, V4L2_FIELD_NONE);
		bad += b.field != V4L2_FIELD_NONE ||
		       b.sequence != (unsigned int)i ||
		       b.timestamp.tv_sec != 20 + i / 2;
		/* Derive each field from the input pattern, not the device output. */
		bad += abs(mean - (40 + 25 * (i / 2) + 55 * ((i & 1) ^ bff))) > 2;
	}
	check(!ioctl(fd, VIDIOC_STREAMOFF, &out));
	check(!ioctl(fd, VIDIOC_STREAMOFF, &in));
	if (bad) {
		fprintf(stderr, "field or metadata mismatches %d\n", bad);
		return 3;
	}
	finish();
	puts("V4L2 IEP 3 interlaced inputs to 6 outputs PASS");
}
