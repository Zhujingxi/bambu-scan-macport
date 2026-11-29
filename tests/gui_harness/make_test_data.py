"""Generate scanner-free test inputs for Bambu Scan's import path.
usage: make_test_data.py <outdir>  -> torus_noisy.obj (40k tris, mm units), sphere_cloud.asc (x y z nx ny nz)"""
import math, random, sys, os

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
random.seed(1)

# Noisy torus: R=40 mm, r=15 mm, 200x100 grid -> 40,000 triangles
U, V, R, r = 200, 100, 40.0, 15.0
with open(os.path.join(out, "torus_noisy.obj"), "w") as f:
    for i in range(U):
        for j in range(V):
            u, v = 2 * math.pi * i / U, 2 * math.pi * j / V
            rr = r + random.gauss(0, 0.15)
            f.write(f"v {(R + rr * math.cos(v)) * math.cos(u):.5f} {(R + rr * math.cos(v)) * math.sin(u):.5f} {rr * math.sin(v):.5f}\n")
    for i in range(U):
        for j in range(V):
            a, b = i * V + j + 1, ((i + 1) % U) * V + j + 1
            c, d = ((i + 1) % U) * V + (j + 1) % V + 1, i * V + (j + 1) % V + 1
            f.write(f"f {a} {b} {c}\nf {a} {c} {d}\n")

# Sphere point cloud with outward normals: radius 30 mm, 60k points
with open(os.path.join(out, "sphere_cloud.asc"), "w") as f:
    for _ in range(60000):
        z = random.uniform(-1, 1); t = random.uniform(0, 2 * math.pi); s = math.sqrt(1 - z * z)
        n = (s * math.cos(t), s * math.sin(t), z)
        f.write("{:.5f} {:.5f} {:.5f} {:.5f} {:.5f} {:.5f}\n".format(*(30 * c + random.gauss(0, 0.05) for c in n), *n))
