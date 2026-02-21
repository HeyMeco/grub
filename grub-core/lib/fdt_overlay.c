/*
 *  GRUB  --  GRand Unified Bootloader
 *  Copyright (C) 2024  Free Software Foundation, Inc.
 *
 *  GRUB is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  GRUB is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with GRUB.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <grub/fdt.h>
#include <grub/misc.h>
#include <grub/mm.h>
#include <grub/dl.h>

/*
 * Apply local fixups: walk the __local_fixups__ node in the overlay and
 * add phandle_delta to every cell referenced by it.  The structure of
 * __local_fixups__ mirrors the overlay tree: properties contain lists of
 * offsets (each a big-endian uint32) into overlay properties that hold
 * phandle values needing adjustment.
 */
static int
fdt_apply_local_fixups (void *overlay, int fixup_node,
			int overlay_node, grub_uint32_t phandle_delta)
{
  int prop_off;
  const char *prop_name;
  grub_uint32_t prop_len;
  int child_fixup, child_overlay;

  /* Process properties in this fixup node. Each property name corresponds
     to a property in overlay_node; the value is a list of uint32 offsets
     into that property where phandles need fixup. */
  prop_off = grub_fdt_first_prop (overlay, fixup_node, &prop_name, &prop_len);
  while (prop_off >= 0)
    {
      const grub_uint32_t *offsets;
      grub_uint32_t target_len;
      grub_uint32_t *target_val;
      grub_uint32_t i;

      offsets = grub_fdt_get_prop_value (overlay, prop_off);
      if (!offsets || (prop_len % sizeof (grub_uint32_t)) != 0)
	return -1;

      /* Find the corresponding property in the overlay node. */
      target_val = (grub_uint32_t *) (grub_addr_t)
	grub_fdt_get_prop (overlay, overlay_node, prop_name, &target_len);
      if (!target_val)
	return -1;

      /* Adjust each referenced phandle. */
      for (i = 0; i < prop_len / sizeof (grub_uint32_t); i++)
	{
	  grub_uint32_t off = grub_be_to_cpu32 (offsets[i]);
	  grub_uint32_t *cell;
	  grub_uint32_t val;

	  if (off + sizeof (grub_uint32_t) > target_len)
	    return -1;

	  cell = (grub_uint32_t *) ((grub_addr_t) target_val + off);
	  val = grub_be_to_cpu32 (*cell);
	  *cell = grub_cpu_to_be32 (val + phandle_delta);
	}

      prop_off = grub_fdt_next_prop (overlay, prop_off, &prop_name, &prop_len);
    }

  /* Recurse into child nodes. */
  child_fixup = grub_fdt_first_node (overlay, fixup_node);
  while (child_fixup >= 0)
    {
      const char *child_name = grub_fdt_get_nodename (overlay, child_fixup);

      child_overlay = grub_fdt_find_subnode (overlay, overlay_node, child_name);
      if (child_overlay < 0)
	return -1;

      if (fdt_apply_local_fixups (overlay, child_fixup,
				  child_overlay, phandle_delta) < 0)
	return -1;

      child_fixup = grub_fdt_next_node (overlay, child_fixup);
    }

  return 0;
}

/*
 * Adjust all phandle and linux,phandle properties in the overlay tree
 * by adding phandle_delta.
 */
static void
fdt_adjust_phandles_recurse (void *overlay, int nodeoffset,
			     grub_uint32_t phandle_delta)
{
  grub_uint32_t len;
  const grub_uint32_t *prop;
  int child;

  prop = grub_fdt_get_prop (overlay, nodeoffset, "phandle", &len);
  if (prop && len == sizeof (grub_uint32_t))
    {
      grub_uint32_t val = grub_be_to_cpu32 (*prop) + phandle_delta;
      grub_fdt_set_prop32 (overlay, nodeoffset, "phandle", val);
    }

  prop = grub_fdt_get_prop (overlay, nodeoffset, "linux,phandle", &len);
  if (prop && len == sizeof (grub_uint32_t))
    {
      grub_uint32_t val = grub_be_to_cpu32 (*prop) + phandle_delta;
      grub_fdt_set_prop32 (overlay, nodeoffset, "linux,phandle", val);
    }

  child = grub_fdt_first_node (overlay, nodeoffset);
  while (child >= 0)
    {
      fdt_adjust_phandles_recurse (overlay, child, phandle_delta);
      child = grub_fdt_next_node (overlay, child);
    }
}

/*
 * Resolve external fixups: for each property in __fixups__, the property
 * name is a label from __symbols__ in the base tree, and the value is a
 * newline-separated list of "path:property:offset" tuples in the overlay
 * that reference that label's phandle.
 */
static int
fdt_resolve_fixups (void *fdt, void *overlay)
{
  int fixups_node, symbols_node;
  int prop_off;
  const char *label;
  grub_uint32_t prop_len;

  fixups_node = grub_fdt_find_subnode (overlay, 0, "__fixups__");
  if (fixups_node < 0)
    return 0; /* No external fixups needed. */

  symbols_node = grub_fdt_find_subnode (fdt, 0, "__symbols__");
  if (symbols_node < 0)
    return -1; /* Base tree must have __symbols__ for fixup resolution. */

  prop_off = grub_fdt_first_prop (overlay, fixups_node, &label, &prop_len);
  while (prop_off >= 0)
    {
      const char *sym_path;
      grub_uint32_t sym_len;
      int target_node;
      const grub_uint32_t *phandle_prop;
      grub_uint32_t phandle_len;
      grub_uint32_t target_phandle;
      const char *fixup_str;
      char *fixup_copy, *p;

      /* Look up the label in the base tree's __symbols__. */
      sym_path = grub_fdt_get_prop (fdt, symbols_node, label, &sym_len);
      if (!sym_path)
	return -1;

      /* Resolve the symbol path to a node and get its phandle. */
      target_node = grub_fdt_find_node_by_path (fdt, sym_path);
      if (target_node < 0)
	return -1;

      phandle_prop = grub_fdt_get_prop (fdt, target_node, "phandle",
					&phandle_len);
      if (!phandle_prop || phandle_len != sizeof (grub_uint32_t))
	return -1;

      target_phandle = grub_be_to_cpu32 (*phandle_prop);

      /* Parse the fixup entries: "path:property:offset\n..." */
      fixup_str = grub_fdt_get_prop_value (overlay, prop_off);
      if (!fixup_str)
	return -1;

      fixup_copy = grub_malloc (prop_len + 1);
      if (!fixup_copy)
	return -1;
      grub_memcpy (fixup_copy, fixup_str, prop_len);
      fixup_copy[prop_len] = '\0';

      p = fixup_copy;
      while (*p)
	{
	  char *entry_end, *colon1, *colon2;
	  const char *path, *prop_name;
	  int overlay_node;
	  grub_uint32_t *target_val, target_prop_len;
	  grub_uint32_t cell_offset;
	  grub_uint32_t *cell;

	  /* Find end of this entry (newline or NUL). */
	  entry_end = grub_strchr (p, '\n');
	  if (entry_end)
	    *entry_end = '\0';

	  /* Skip empty entries. */
	  if (*p == '\0')
	    {
	      if (entry_end)
		p = entry_end + 1;
	      else
		break;
	      continue;
	    }

	  /* Parse "path:property:offset". */
	  colon1 = grub_strchr (p, ':');
	  if (!colon1)
	    {
	      grub_free (fixup_copy);
	      return -1;
	    }
	  *colon1 = '\0';
	  path = p;

	  colon2 = grub_strchr (colon1 + 1, ':');
	  if (!colon2)
	    {
	      grub_free (fixup_copy);
	      return -1;
	    }
	  *colon2 = '\0';
	  prop_name = colon1 + 1;
	  cell_offset = grub_strtoul (colon2 + 1, NULL, 10);

	  overlay_node = grub_fdt_find_node_by_path (overlay, path);
	  if (overlay_node < 0)
	    {
	      grub_free (fixup_copy);
	      return -1;
	    }

	  target_val = (grub_uint32_t *) (grub_addr_t)
	    grub_fdt_get_prop (overlay, overlay_node, prop_name,
			       &target_prop_len);
	  if (!target_val
	      || cell_offset + sizeof (grub_uint32_t) > target_prop_len)
	    {
	      grub_free (fixup_copy);
	      return -1;
	    }

	  cell = (grub_uint32_t *) ((grub_addr_t) target_val + cell_offset);
	  *cell = grub_cpu_to_be32 (target_phandle);

	  if (entry_end)
	    p = entry_end + 1;
	  else
	    break;
	}

      grub_free (fixup_copy);

      prop_off = grub_fdt_next_prop (overlay, prop_off, &label, &prop_len);
    }

  return 0;
}

/*
 * Recursively merge properties and child nodes from an overlay subtree
 * into a target node in the base tree.
 *
 * Note: grub_fdt_set_prop and grub_fdt_add_subnode may shift offsets in
 * the base FDT, so we must re-resolve overlay_node after each structural
 * change to the base tree. The overlay tree is read-only here.
 */
static int
fdt_merge_overlay_node (void *fdt, int target_offset,
			const void *overlay, int overlay_node)
{
  int prop_off;
  const char *prop_name;
  grub_uint32_t prop_len;
  int child;

  /* Copy all properties from the overlay node to the target. */
  prop_off = grub_fdt_first_prop (overlay, overlay_node,
				  &prop_name, &prop_len);
  while (prop_off >= 0)
    {
      const void *val = grub_fdt_get_prop_value (overlay, prop_off);

      if (!val && prop_len > 0)
	return -1;

      if (grub_fdt_set_prop (fdt, target_offset, prop_name,
			     val, prop_len) < 0)
	return -1;

      prop_off = grub_fdt_next_prop (overlay, prop_off,
				     &prop_name, &prop_len);
    }

  /* Recurse into child nodes. */
  child = grub_fdt_first_node (overlay, overlay_node);
  while (child >= 0)
    {
      const char *child_name = grub_fdt_get_nodename (overlay, child);
      int target_child;

      target_child = grub_fdt_find_subnode (fdt, target_offset, child_name);
      if (target_child < 0)
	{
	  target_child = grub_fdt_add_subnode (fdt, target_offset, child_name);
	  if (target_child < 0)
	    return -1;
	}

      if (fdt_merge_overlay_node (fdt, target_child, overlay, child) < 0)
	return -1;

      child = grub_fdt_next_node (overlay, child);
    }

  return 0;
}

/*
 * Merge overlay __symbols__ into the base tree's __symbols__ node.
 * This allows chaining multiple overlays that reference each other.
 */
static int
fdt_merge_symbols (void *fdt, const void *overlay)
{
  int overlay_sym, base_sym;
  int prop_off;
  const char *prop_name;
  grub_uint32_t prop_len;

  overlay_sym = grub_fdt_find_subnode (overlay, 0, "__symbols__");
  if (overlay_sym < 0)
    return 0; /* Nothing to merge. */

  base_sym = grub_fdt_find_subnode (fdt, 0, "__symbols__");
  if (base_sym < 0)
    {
      base_sym = grub_fdt_add_subnode (fdt, 0, "__symbols__");
      if (base_sym < 0)
	return -1;
    }

  prop_off = grub_fdt_first_prop (overlay, overlay_sym,
				  &prop_name, &prop_len);
  while (prop_off >= 0)
    {
      const void *val = grub_fdt_get_prop_value (overlay, prop_off);

      if (grub_fdt_set_prop (fdt, base_sym, prop_name, val, prop_len) < 0)
	return -1;

      /* Re-resolve base_sym after structural change. */
      base_sym = grub_fdt_find_subnode (fdt, 0, "__symbols__");
      if (base_sym < 0)
	return -1;

      prop_off = grub_fdt_next_prop (overlay, prop_off,
				     &prop_name, &prop_len);
    }

  return 0;
}

int
grub_fdt_overlay_apply (void *fdt, grub_size_t fdt_size,
			const void *overlay)
{
  grub_uint32_t phandle_delta;
  int local_fixups, fragment;
  void *overlay_copy;
  grub_uint32_t overlay_size;

  if (grub_fdt_check_header_nosize (fdt) != 0)
    return -1;
  if (grub_fdt_check_header_nosize (overlay) != 0)
    return -1;

  (void) fdt_size;

  /* Work on a copy of the overlay since we modify it during fixups. */
  overlay_size = grub_fdt_get_totalsize (overlay);
  overlay_copy = grub_malloc (overlay_size);
  if (!overlay_copy)
    return -1;
  grub_memcpy (overlay_copy, overlay, overlay_size);

  /* Step 1: Get max phandle from the base tree. */
  phandle_delta = grub_fdt_get_max_phandle (fdt);

  /* Step 2: Apply local fixups in the overlay. */
  local_fixups = grub_fdt_find_subnode (overlay_copy, 0, "__local_fixups__");
  if (local_fixups >= 0)
    {
      if (fdt_apply_local_fixups (overlay_copy, local_fixups,
				  0, phandle_delta) < 0)
	{
	  grub_free (overlay_copy);
	  return -1;
	}
    }

  /* Step 3: Adjust all phandle values in the overlay. */
  fdt_adjust_phandles_recurse (overlay_copy, 0, phandle_delta);

  /* Step 4: Resolve external fixups. */
  if (fdt_resolve_fixups (fdt, overlay_copy) < 0)
    {
      grub_free (overlay_copy);
      return -1;
    }

  /* Step 5: Merge each fragment's __overlay__ into the base tree. */
  fragment = grub_fdt_first_node (overlay_copy, 0);
  while (fragment >= 0)
    {
      const char *frag_name = grub_fdt_get_nodename (overlay_copy, fragment);
      int overlay_node, target_node;
      const char *target_path;
      const grub_uint32_t *target_phandle;
      grub_uint32_t len;

      /* Skip metadata nodes (__fixups__, __local_fixups__, __symbols__). */
      if (frag_name[0] == '_')
	{
	  fragment = grub_fdt_next_node (overlay_copy, fragment);
	  continue;
	}

      /* Find the __overlay__ subnode. */
      overlay_node = grub_fdt_find_subnode (overlay_copy, fragment,
					    "__overlay__");
      if (overlay_node < 0)
	{
	  fragment = grub_fdt_next_node (overlay_copy, fragment);
	  continue;
	}

      /* Determine the target node in the base tree. */
      target_path = grub_fdt_get_prop (overlay_copy, fragment,
				       "target-path", &len);
      if (target_path)
	{
	  target_node = grub_fdt_find_node_by_path (fdt, target_path);
	}
      else
	{
	  target_phandle = grub_fdt_get_prop (overlay_copy, fragment,
					      "target", &len);
	  if (!target_phandle || len != sizeof (grub_uint32_t))
	    {
	      grub_free (overlay_copy);
	      return -1;
	    }
	  target_node = grub_fdt_find_node_by_phandle (fdt,
						       grub_be_to_cpu32 (*target_phandle));
	}

      if (target_node < 0)
	{
	  grub_free (overlay_copy);
	  return -1;
	}

      /* Merge the overlay subtree into the target. */
      if (fdt_merge_overlay_node (fdt, target_node,
				  overlay_copy, overlay_node) < 0)
	{
	  grub_free (overlay_copy);
	  return -1;
	}

      fragment = grub_fdt_next_node (overlay_copy, fragment);
    }

  /* Step 6: Merge overlay symbols into the base tree. */
  if (fdt_merge_symbols (fdt, overlay_copy) < 0)
    {
      grub_free (overlay_copy);
      return -1;
    }

  grub_free (overlay_copy);
  return 0;
}
