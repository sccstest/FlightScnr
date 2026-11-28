"""Build the gift box cradle: a smooth heightmap solid that the screen-up radar stand nests in.

Usage:  python make_cradle.py <stand_placed.stl> <out_cradle.stl>

<stand_placed.stl> is the radar stand exported (binary STL, mm) from the design in its box pose:
screen opening facing +Z, centred on X/Y, lowest point at Z = 5.4 (floor 2.4 + 3 mm under it).
Needs numpy. Prints the closest stand-to-cradle gap; it must stay above 0.
"""
import sys, numpy as np
src, out = sys.argv[1], sys.argv[2]
FL, CAP, VCLR, HCLR = 2.4, 55.0, 1.0, 1.5     # floor top, cradle cap height, vertical / sideways clearance
W, D = 128.4, 128.4                             # cradle footprint (fits the 130 x 130 cavity with its corner fillets)
G = 0.5
data = np.fromfile(src, dtype=np.uint8)
n = int.from_bytes(data[80:84].tobytes(), 'little')
rec = np.frombuffer(data[84:84+n*50].tobytes(), dtype=np.dtype([('n','<f4',3),('v','<f4',(3,3)),('a','<u2')]))
V = rec['v'].astype(float)                       # (n,3,3)
pts = np.concatenate([V.reshape(-1,3), V.mean(1), (V[:,0]+V[:,1])/2, (V[:,1]+V[:,2])/2, (V[:,0]+V[:,2])/2])
xs = np.arange(-W/2, W/2+1e-9, G); ys = np.arange(-D/2, D/2+1e-9, G)
nx, ny = len(xs), len(ys)
ix = np.round((pts[:,0]+W/2)/G).astype(int); iy = np.round((pts[:,1]+D/2)/G).astype(int)
ok = (ix>=0)&(ix<nx)&(iy>=0)&(iy<ny)
under = np.full((ny,nx), np.inf)
np.minimum.at(under, (iy[ok], ix[ok]), pts[ok,2])
def minfilter(a, r):
    k = int(np.ceil(r/G)); outa = a.copy()
    for dy in range(-k,k+1):
        for dx in range(-k,k+1):
            if dx*dx+dy*dy > (r/G)**2: continue
            sh = np.full_like(a, np.inf)
            ys0, ys1 = max(0,dy), ny+min(0,dy); xs0, xs1 = max(0,dx), nx+min(0,dx)
            sh[ys0:ys1, xs0:xs1] = a[ys0-dy:ys1-dy, xs0-dx:xs1-dx]
            outa = np.minimum(outa, sh)
    return outa
def maxfilter(a, r): return -minfilter(-a, r)
u = minfilter(under, HCLR)                       # sideways clearance on slopes
h = np.minimum(u - VCLR, CAP)                    # cradle top
h = np.where(np.isinf(h), CAP, h)
h = np.minimum(h, maxfilter(minfilter(h, 6.0), 6.0))   # open: removes spikes into grille slots and boss columns
def blur(a, sigma):
    k = int(3*sigma/G); x = np.arange(-k, k+1)*G; w = np.exp(-x**2/(2*sigma**2)); w /= w.sum()
    p = np.pad(a, k, mode='edge')
    p = np.apply_along_axis(lambda r: np.convolve(r, w, mode='valid'), 1, p)
    p = np.apply_along_axis(lambda c: np.convolve(c, w, mode='valid'), 0, p)
    return p
# Constrained smoothing: blur, clip under the safe surface, repeat. Then one last blur and drop the
# whole surface by however much it pokes above the safe surface, so the final result is smooth everywhere
# (including a rounded valley bottom) and still never touches the stand.
safe = h.copy()
s = blur(minfilter(h, 4.0), 5.0)
for _ in range(40):
    s = blur(np.minimum(s, safe), 2.5)
# Where the smooth surface still pokes above the safe one (mainly the sharp crease), lower it with a
# smooth local dent instead of dropping everything; then remove any tiny remainder.
poke = np.maximum(s - safe, 0.0)
dent = blur(maxfilter(poke, 5.0), 3.0)
dent = dent * (poke.max() / max(dent.max(), 1e-9)) if poke.max() > 0 else dent
s = s - dent
over = max(0.0, float((s - safe).max()))
print('local dent max (mm)', round(float(dent.max()), 2), ' extra overall drop (mm)', round(over, 2))
h = s - over
h = np.clip(h, FL + 0.8, CAP)
print('lowest top', round(h.min(),2), 'stand lowest', round(under[np.isfinite(under)].min(),2), 'cap cells %', round(100*np.mean(h>=CAP-1e-6),1))
# interference check: cradle top must stay below every stand point
pz = h[iy[ok], ix[ok]]
print('min gap stand-cradle', round((pts[ok,2]-pz).min(),3))
# mesh: top grid, bottom plane, four walls
X, Y = np.meshgrid(xs, ys)
top = np.stack([X, Y, h], -1); bot = np.stack([X, Y, np.full_like(h, FL)], -1)
tris = []
def quad(a,b,c,d): tris.append(np.stack([a,b,c],-2)); tris.append(np.stack([a,c,d],-2))
quad(top[:-1,:-1], top[:-1,1:], top[1:,1:], top[1:,:-1])          # top faces up
quad(bot[:-1,:-1], bot[1:,:-1], bot[1:,1:], bot[:-1,1:])          # bottom faces down
quad(bot[0,:-1], bot[0,1:], top[0,1:], top[0,:-1])                 # -Y wall
quad(bot[-1,1:], bot[-1,:-1], top[-1,:-1], top[-1,1:])             # +Y wall
quad(bot[1:,0], bot[:-1,0], top[:-1,0], top[1:,0])                 # -X wall
quad(bot[:-1,-1], bot[1:,-1], top[1:,-1], top[:-1,-1])             # +X wall
T = np.concatenate([t.reshape(-1,3,3) for t in tris])
nrm = np.cross(T[:,1]-T[:,0], T[:,2]-T[:,0]); nrm /= np.maximum(np.linalg.norm(nrm,axis=1,keepdims=True),1e-12)
outrec = np.zeros(len(T), dtype=rec.dtype); outrec['n']=nrm; outrec['v']=T
with open(out,'wb') as f:
    f.write(b'cradle'.ljust(80, b' ')); f.write(np.uint32(len(T)).tobytes()); f.write(outrec.tobytes())
vol = (h-FL).sum()*G*G
print('triangles', len(T), 'volume cm3', round(vol/1000,1))
