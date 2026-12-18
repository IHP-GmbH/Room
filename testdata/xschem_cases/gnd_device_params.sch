v {xschem version=3.4.7 file_version=1.2}
G {}
K {}
V {}
S {}
E {}
N 0 -40 0 0 {lab=GND}
N 0 -80 40 -80 {lab=G}
C {devices/gnd.sym} 0 0 0 0 {name=l1 lab=GND}
C {lab_pin.sym} 40 -80 0 0 {name=p1 sig_type=std_logic lab=G}
C {devices/code_shown.sym} 120 -40 0 0 {name=MODEL only_toplevel=true format="tcleval( @value )" value=".lib cornerMOSlv.lib mos_tt
"}
C {sg13g2_pr/sg13_lv_nmos.sym} 80 -80 0 0 {name=M1
l=0.45u
w=1.0u
ng=1
m=1
model=sg13_lv_nmos
spiceprefix=X
}
