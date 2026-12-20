import sys
from PIL import Image; import numpy as np
a=np.asarray(Image.open(sys.argv[1]).convert('RGB')).astype(float); h,w,_=a.shape; a=a[:, :int(w*0.62)]/255.0; a=np.where(a<=0.04045,a/12.92,((a+0.055)/1.055)**2.4)*255.0
m=a.reshape(-1,3).mean(axis=0); p=np.percentile(a.reshape(-1,3),95,axis=0)
print("mean nodes %.1f tris %.1f entries %.2f | p95 nodes %.0f tris %.0f entries %.1f | saturated nodes %.1f%%" % (m[0]/255*128, m[1]/255*64, m[2]/255*32, p[0]/255*128, p[1]/255*64, p[2]/255*32, 100*(a[:,:,0]>=254).mean()))
