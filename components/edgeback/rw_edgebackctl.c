/*
 * rw_edgebackctl.c -- CLI control and diagnostics utility for /dev/redwood-edgeback.
 * Links ONLY libSystem.B.dylib.
 */
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "board/edgeback.h"

static void
usage(const char *prog)
{
	fprintf(stderr,
	    "Usage:\n"
	    "  %s status\n"
	    "  %s enable\n"
	    "  %s disable\n"
	    "  %s reload\n"
	    "  %s test-back [portrait|land-r|land-l]\n"
	    "  %s test-root-back [portrait|land-r|land-l]\n",
	    prog, prog, prog, prog, prog, prog);
}

static int
open_eb(int oflag)
{
	int fd = open(RW_EB_DEVICE, oflag);
	if (fd < 0) {
		fprintf(stderr, "rw-edgebackctl: open(%s): %s\n", RW_EB_DEVICE, strerror(errno));
	}
	return fd;
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		usage(argv[0]);
		return 2;
	}

	const char *cmd = argv[1];
	if (strcmp(cmd, "reload") == 0) {
		uint32_t rc = notify_post("com.redwood.edgeback/reload");
		if (rc != NOTIFY_STATUS_OK) {
			fprintf(stderr, "rw-edgebackctl: notify_post failed (%u)\n", rc);
			return 1;
		}
		printf("RELOAD_POSTED\n");
		return 0;
	}

	if (strcmp(cmd, "status") == 0) {
		int fd = open_eb(O_RDONLY);
		if (fd < 0) {
			return 1;
		}
		struct rw_edgeback_config cfg;
		struct rw_edgeback_stats st;
		memset(&cfg, 0, sizeof(cfg));
		memset(&st, 0, sizeof(st));
		if (ioctl(fd, RW_EB_IOC_GET_CONFIG, &cfg) != 0 ||
		    ioctl(fd, RW_EB_IOC_GET_STATS, &st) != 0) {
			fprintf(stderr, "rw-edgebackctl: ioctl: %s\n", strerror(errno));
			close(fd);
			return 1;
		}
		close(fd);
		printf("enabled=%u ui_attached=%u orientation=%u ctx_flags=0x%x state=%u synth_active=%u\n",
		    st.enabled, st.ui_attached, st.orientation, st.context_flags, st.state, st.synth_active);
		printf("config: edge_mask=0x%x width=%upt slop=%upt arm=%upt hyst=%upt top=%upm bot=%upm kb_bot=%upm avoid_kb=%u landscape=%u home_off=%u haptic=%u\n",
		    cfg.edge_mask, cfg.edge_width_pt, cfg.slop_pt, cfg.arm_dist_pt, cfg.cancel_hyst_pt,
		    cfg.top_exclude_permille, cfg.bottom_exclude_permille, cfg.kb_bottom_exclude_permille,
		    cfg.avoid_keyboard, cfg.landscape_mode, cfg.disable_on_home, cfg.haptic_strength);
		printf("stats: touches=%u cand=%u tap=%u vert=%u out=%u to=%u mt=%u start=%u arm=%u unarm=%u commit=%u flick=%u cancel=%u lhint=%u lconf=%u synth=%u sabort=%u bypass=%u uievt=%u uidrop=%u haptics=%u\n",
		    st.touches_seen, st.edge_candidates,
		    st.flushed_tap, st.flushed_vertical, st.flushed_outward, st.flushed_timeout, st.flushed_multitouch,
		    st.gestures_started, st.gestures_armed, st.gestures_unarmed,
		    st.commits, st.commits_flick, st.cancels, st.landscape_hints, st.landscape_confirms,
		    st.synth_started, st.synth_aborted, st.context_bypasses,
		    st.ui_events_emitted, st.ui_events_dropped, st.haptics_fired);
		return 0;
	}

	if (strcmp(cmd, "enable") == 0 || strcmp(cmd, "disable") == 0) {
		int fd = open_eb(O_RDWR);
		if (fd < 0) {
			return 1;
		}
		struct rw_edgeback_config cfg;
		memset(&cfg, 0, sizeof(cfg));
		if (ioctl(fd, RW_EB_IOC_GET_CONFIG, &cfg) != 0) {
			fprintf(stderr, "rw-edgebackctl: GET_CONFIG: %s\n", strerror(errno));
			close(fd);
			return 1;
		}
		cfg.enabled = (strcmp(cmd, "enable") == 0) ? 1u : 0u;
		if (ioctl(fd, RW_EB_IOC_SET_CONFIG, &cfg) != 0) {
			fprintf(stderr, "rw-edgebackctl: SET_CONFIG: %s\n", strerror(errno));
			close(fd);
			return 1;
		}
		close(fd);
		printf("EDGEBACK_%s\n", cfg.enabled ? "ENABLED" : "DISABLED");
		return 0;
	}

	if (strcmp(cmd, "test-back") == 0 || strcmp(cmd, "test-root-back") == 0) {
		bool is_root = (strcmp(cmd, "test-root-back") == 0);
		int fd = open_eb(O_RDWR);
		if (fd < 0) {
			return 1;
		}
		struct rw_edgeback_synth_req req;
		memset(&req, 0, sizeof(req));
		req.ui_y_permille = 380u;
		if (argc >= 3) {
			if (strcmp(argv[2], "portrait") == 0) {
				req.orientation = RW_EB_ORIENT_PORTRAIT;
			} else if (strcmp(argv[2], "land-r") == 0) {
				req.orientation = RW_EB_ORIENT_LANDSCAPE_RIGHT;
			} else if (strcmp(argv[2], "land-l") == 0) {
				req.orientation = RW_EB_ORIENT_LANDSCAPE_LEFT;
			} else {
				fprintf(stderr, "Unknown orientation '%s'\n", argv[2]);
				close(fd);
				return 2;
			}
		}
		(void)notify_post("com.redwood.edgeback/test_arm");
		usleep(12000);
		if (ioctl(fd, RW_EB_IOC_TEST_SYNTH, &req) != 0) {
			fprintf(stderr, "rw-edgebackctl: TEST_SYNTH: %s\n", strerror(errno));
			close(fd);
			return 1;
		}
		close(fd);
		uint32_t rc = notify_post("com.redwood.edgeback/test_commit");
		if (rc != NOTIFY_STATUS_OK) {
			fprintf(stderr, "rw-edgebackctl: notify_post failed (%u)\n", rc);
			return 1;
		}
		printf("%s\n", is_root ? "TEST_ROOT_BACK_STARTED" : "TEST_SYNTH_STARTED");
		return 0;
	}

	usage(argv[0]);
	return 2;
}
