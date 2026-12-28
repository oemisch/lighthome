//! Fabric-bound, append-only peer reservations. Transport or power loss
//! never makes a reserved node ID reusable. Persist enclosing authenticated
//! fabric record atomically before observing a successful mutation.
const CAPACITY:usize=64;
pub const RESERVED:u8=1;
pub const COMPLETION_PENDING:u8=2;
pub const CONFIRMED:u8=3;

#[repr(C)]
#[derive(Clone,Copy,Debug,Default,PartialEq,Eq)]
pub struct Entry {
    pub(crate) node:u64,
    pub(crate) vid:u16,
    pub(crate) pid:u16,
    pub(crate) state:u8,
    reserved:[u8;3],
}
#[repr(C)]
pub struct Ledger {
    count:u64,
    entries:[Entry;CAPACITY],
}
const _:()=assert!(core::mem::size_of::<Ledger>()==1032);
impl Ledger {
    fn node_for(index:usize,local:u64)->u64 {
        let n=index as u64+1;
        if n>=local {n+1}else{n}
    }
    fn valid(&self,local:u64)->bool{
        if local==0||local>0xffffffefffffffff||self.count>CAPACITY as u64{return false;}
        self.entries.iter().enumerate().all(|(i,e)|{
            if i>=self.count as usize {*e==Entry::default()}
            else{e.node==Self::node_for(i,local)&&e.vid!=0&&e.pid!=0&&
                matches!(e.state,RESERVED|COMPLETION_PENDING|CONFIRMED)&&e.reserved==[0;3]}
        })
    }
    fn reserve(&mut self,local:u64,vid:u16,pid:u16)->Option<u64>{
        if !self.valid(local)||self.count==CAPACITY as u64||vid==0||pid==0{return None;}
        let i=self.count as usize;
        let node=Self::node_for(i,local);
        self.entries[i]=Entry{node,vid,pid,state:RESERVED,reserved:[0;3]};
        self.count+=1;
        Some(node)
    }
    pub(crate) fn lookup(&self,local:u64,node:u64)->Option<Entry>{
        if !self.valid(local){return None;}
        self.entries[..self.count as usize].iter().find(|e|e.node==node).copied()
    }
    fn transition(&mut self,local:u64,node:u64,next:u8)->bool{
        if !self.valid(local)||!matches!(next,COMPLETION_PENDING|CONFIRMED){return false;}
        let Some(entry)=self.entries[..self.count as usize].iter_mut().find(|e|e.node==node)else{return false;};
        if next==entry.state{return true;} // idempotent retry of same durable write
        if next!=entry.state+1{return false;}
        entry.state=next;true
    }
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_peer_ledger_valid(ledger:*const Ledger,local:u64)->bool{
    (unsafe{ledger.as_ref()}).is_some_and(|l|l.valid(local))
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_peer_ledger_reserve(ledger:*mut Ledger,local:u64,vid:u16,pid:u16)->u64{
    (unsafe{ledger.as_mut()}).and_then(|l|l.reserve(local,vid,pid)).unwrap_or(0)
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_peer_ledger_transition(ledger:*mut Ledger,local:u64,node:u64,next:u8)->bool{
    (unsafe{ledger.as_mut()}).is_some_and(|l|l.transition(local,node,next))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lh_peer_ledger_lookup(ledger:*const Ledger,local:u64,node:u64,out:*mut Entry)->bool{
    let Some(out)=(unsafe{out.as_mut()})else{return false;};
    *out=Entry::default();
    let Some(entry)=(unsafe{ledger.as_ref()}).and_then(|l|l.lookup(local,node))else{return false;};
    *out=entry;true
}

#[cfg(test)]
mod tests{
    use super::*;
    fn empty()->Ledger{Ledger{count:0,entries:[Entry::default();CAPACITY]}}
    #[test]
    fn reservations_skip_local_and_are_never_reused(){
        let mut l=empty();
        assert_eq!(l.reserve(2,1,1),Some(1));
        assert_eq!(l.reserve(2,1,1),Some(3));
        assert!(!l.transition(2,3,CONFIRMED));
        assert!(l.transition(2,3,COMPLETION_PENDING));
        assert!(l.transition(2,3,CONFIRMED));
        assert!(l.transition(2,3,CONFIRMED));
        assert!(!l.transition(2,3,COMPLETION_PENDING));
        assert!(!l.transition(2,1,CONFIRMED));
        // Reservation 1 is left unresolved, never reused.
        for n in 4..=65 {assert_eq!(l.reserve(2,1,1),Some(n));}
        assert_eq!(l.reserve(2,1,1),None);
        assert_eq!(l.lookup(2,1).unwrap().state,RESERVED);
        assert_eq!(l.lookup(2,3).unwrap().state,CONFIRMED);
        assert_eq!(l.lookup(2,2),None);
        assert_eq!(l.lookup(1,3),None);
        assert!(l.valid(2));
        assert!(!l.valid(1)); // another controller cannot adopt this ledger
    }
    #[test]
    fn malformed_records_fail_closed(){
        let mut l=empty();
        assert_eq!(l.reserve(10,0,1),None);
        assert_eq!(l.reserve(10,1,1),Some(1));
        l.entries[0].state=0;
        assert_eq!(l.reserve(10,1,1),None);
        l.entries[0].state=1;l.entries[1].node=9;
        assert!(!l.valid(10));
    }
}
