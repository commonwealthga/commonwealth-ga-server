#!/usr/bin/env python3
"""Write a UDK-importable T3D: a small lab room plus a row of spare kit pieces to duplicate."""
import sys

A, B = "CP_Lab_Architecture01", "CP_Lab_Architecture_B"
C, D = "CP_Lab_Architecture_C", "CP_Lab_Architecture_D.Meshes"
CRATE = "Commonwealth_CoverProps.crate_small_01_ASE"
WALL = f"{A}.ASE_CP_WallB_256x256"

# (mesh, x, y, z, yaw, scale)
ROOM = [(f"{D}.ASE_CP_Lab_FloorB_768x768", 0, 0, 0, 0, 1)]
ROOM += [(WALL, x, y, 0, 0, 1) for y in (-384, 384) for x in (-384, -128, 128)]
ROOM += [(WALL, -384, y, 0, 16384, 1) for y in (-384, -128, 128)]
ROOM += [(CRATE, -150, 150, 24, 0, 1), (CRATE, 100, 100, 24, 8192, 2)]

SPARES = [
    f"{D}.ASE_CP_Lab_FloorB_768x768", f"{C}.ASE_CP_LabC_FloorA_768x768", WALL,
    f"{A}.ASE_CP_WallB_256x128", f"{A}.ASE_CP_WallA_256x256", f"{A}.ASE_CP_WallM_256x256",
    f"{C}.ASE_CP_LABC_WallE_256", f"{C}.ASE_CP_LABC_WallE_512", f"{C}.ASE_CP_LABC_WallE_CR",
    f"{C}.ASE_CP_LABC_WallGateA_512x256", f"{A}.ASE_CP_Column_256", f"{C}.ASE_CP_LAB_Ramp_256",
    f"{C}.ASE_CP_LAB_RoofC_256x768", f"{B}.Walls.ASE_CP_DoorA_256", f"{C}.ASE_CP_LabC_GasCyl_Lg",
    "Commonwealth_CoverProps.Container_A_ASE",
]
LIGHTS = [(0, 0, 200), (-250, -250, 200), (250, 250, 200)]


def mesh_actor(i, mesh, x, y, z, yaw, scale):
    comp = f"StaticMeshComponent_{i}"
    return f"""      Begin Actor Class=StaticMeshActor Name=StaticMeshActor_{i} Archetype=StaticMeshActor'Engine.Default__StaticMeshActor'
         Begin Object Class=StaticMeshComponent Name=StaticMeshComponent0 ObjName={comp} Archetype=StaticMeshComponent'Engine.Default__StaticMeshActor:StaticMeshComponent0'
            StaticMesh=StaticMesh'{mesh}'
            Name="{comp}"
            ObjectArchetype=StaticMeshComponent'Engine.Default__StaticMeshActor:StaticMeshComponent0'
         End Object
         StaticMeshComponent={comp}
         Components(0)={comp}
         CollisionComponent={comp}
         Location=(X={x:.6f},Y={y:.6f},Z={z:.6f})
         Rotation=(Pitch=0,Yaw={yaw},Roll=0)
         DrawScale={scale:.6f}
         Tag="StaticMeshActor"
         Name="StaticMeshActor_{i}"
         ObjectArchetype=StaticMeshActor'Engine.Default__StaticMeshActor'
      End Actor
"""


def plain_actor(cls, i, x, y, z):
    return f"""      Begin Actor Class={cls} Name={cls}_{i} Archetype={cls}'Engine.Default__{cls}'
         Location=(X={x:.6f},Y={y:.6f},Z={z:.6f})
         Tag="{cls}"
         Name="{cls}_{i}"
         ObjectArchetype={cls}'Engine.Default__{cls}'
      End Actor
"""


actors = ROOM + [(m, -4000 + 1000 * (i % 8), 2000 + 1200 * (i // 8), 0, 0, 1) for i, m in enumerate(SPARES)]
body = "".join(mesh_actor(100 + i, *a) for i, a in enumerate(actors))
body += "".join(plain_actor("PointLight", 100 + i, *p) for i, p in enumerate(LIGHTS))
body += plain_actor("PlayerStart", 100, 200, -200, 100)
out = sys.argv[1] if len(sys.argv) > 1 else "lab_starter.t3d"
with open(out, "w", newline="\r\n") as f:
    f.write(f"Begin Map\n   Begin Level\n{body}   End Level\nBegin Surface\nEnd Surface\nEnd Map\n")
print(out, len(actors), "meshes")
