/* Only for translated code (gen/): guest memory through the local base D, guest stack through r4. */
#ifndef GEN_H
#define GEN_H
#define rd8(a) rda8(D, a)
#define rd16(a) rda16(D, a)
#define rd32(a) rda32(D, a)
#define rd64(a) rda64(D, a)
#define rdf32(a) rdaf32(D, a)
#define rdf64(a) rdaf64(D, a)
#define wr8(a, v) wra8(D, a, v)
#define wr16(a, v) wra16(D, a, v)
#define wr32(a, v) wra32(D, a, v)
#define wr64(a, v) wra64(D, a, v)
#define wrf32(a, v) wraf32(D, a, v)
#define wrf64(a, v) wraf64(D, a, v)
#define PUSH(v) (r4 -= 4u, wra32(D, r4, v))
#define POP() (r4 += 4u, rda32(D, r4 - 4u))
#endif
