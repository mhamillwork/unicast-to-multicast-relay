/* SPDX-License-Identifier: MIT */
#ifndef GP_CILIUM_MAPS_H
#define GP_CILIUM_MAPS_H

#include <stdbool.h>
#include <stdint.h>

#include "gp_mcast_ctrl.h"

struct gp_cilium_maps {
	int		outer_fd;
	char		pin_dir[256];
	char		vxlan_iface[16];
	bool		dry_run;	/* true when pinned maps are absent */
};

int gp_cilium_maps_open(struct gp_cilium_maps *maps, const char *pin_dir,
			const char *vxlan_iface);
void gp_cilium_maps_close(struct gp_cilium_maps *maps);
int gp_cilium_apply_plan(struct gp_cilium_maps *maps,
			 const struct gp_mcast_plan *plan,
			 bool allow_deletes);

#endif /* GP_CILIUM_MAPS_H */
