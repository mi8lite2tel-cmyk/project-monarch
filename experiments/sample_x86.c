typedef struct { float x,y,z,w; } V;
/* transform + bbox-like loop: typical engine code */
void xf(V* restrict d, const V* s, const float* m, long n){
  for(long i=0;i<n;i++){ V v=s[i];
    d[i].x=m[0]*v.x+m[4]*v.y+m[8]*v.z+m[12];
    d[i].y=m[1]*v.x+m[5]*v.y+m[9]*v.z+m[13];
    d[i].z=m[2]*v.x+m[6]*v.y+m[10]*v.z+m[14];
    d[i].w=m[3]*v.x+m[7]*v.y+m[11]*v.z+m[15]; } }
struct N { struct N* next; int key; int val; };
int find(struct N* p,int k){ while(p){ if(p->key==k) return p->val; p=p->next;} return -1; }
