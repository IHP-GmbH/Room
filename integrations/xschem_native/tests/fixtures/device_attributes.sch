v {xschem version=3.4.8RC file_version=1.2}
G {}
K {}
V {}
S {}
E {}
C {res.sym} 0 0 0 0 {name=R1 value=1k m=2 tc1=0.01}
C {capa.sym} 100 0 0 0 {name=C1 value=1p m=4 ic=0.5}
C {ind.sym} 200 0 0 0 {name=L1 value=1n m=2}
C {vsource.sym} 300 0 0 0 {name=V1 value=1.2 savecurrent=true}
C {isource.sym} 400 0 0 0 {name=I1 value=1u}
C {nmos4.sym} 500 0 0 0 {name=M1 model=n w=1u l=1u m=3}
C {code_shown.sym} 600 0 0 0 {name=s1 value=".include \\"models.txt\\"" only_toplevel=false}
