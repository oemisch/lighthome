//! Poll an exclusive operation in place. Cancellation never re-polls a
//! completed future and never fabricates a successful result. Its owner
//! drops it immediately on None, running transport and secret cleanup.
use core::{future::Future, pin::Pin, task::{Context,Poll,Waker}};

#[inline]
pub(crate) fn poll_until_cancelled<F:Future>(
    mut task:Pin<&mut F>, mut cancelled:impl FnMut()->bool,
    mut service:impl FnMut(), mut wait:impl FnMut(),
)->Option<F::Output>{
    let mut cx=Context::from_waker(Waker::noop());
    loop{
        if cancelled(){return None;}
        service();
        // A durable success returned by a poll wins over a concurrently
        // requested cancellation; callers must report the actual result.
        if let Poll::Ready(value)=task.as_mut().poll(&mut cx){return Some(value);}
        wait();
    }
}

#[cfg(test)]
mod tests{
    use super::*;
    use core::cell::Cell;
    struct Probe<'a>{polls:&'a Cell<u8>,drops:&'a Cell<u8>,commit_on_poll:Option<u8>,late_cancel:&'a Cell<bool>}
    impl Future for Probe<'_>{
        type Output=u64;
        fn poll(self:Pin<&mut Self>,_:&mut Context<'_>)->Poll<u64>{
            let next=self.polls.get()+1;self.polls.set(next);
            if self.commit_on_poll==Some(next){self.late_cancel.set(true);Poll::Ready(42)}
            else{Poll::Pending}
        }
    }
    impl Drop for Probe<'_>{fn drop(&mut self){self.drops.set(self.drops.get()+1);}}
    #[test]
    fn cancellation_before_first_poll_has_no_protocol_side_effect(){
        let polls=Cell::new(0);let drops=Cell::new(0);let cancel=Cell::new(true);
        let mut future=Probe{polls:&polls,drops:&drops,commit_on_poll:None,late_cancel:&cancel};
        assert_eq!(poll_until_cancelled(Pin::new(&mut future),||cancel.get(),||panic!(),||panic!()),None);
        drop(future);assert_eq!((polls.get(),drops.get()),(0,1));
    }
    #[test]
    fn cancellation_drops_pending_transaction_and_does_not_poll_again(){
        let polls=Cell::new(0);let drops=Cell::new(0);let cancel=Cell::new(false);
        let mut future=Probe{polls:&polls,drops:&drops,commit_on_poll:None,late_cancel:&cancel};
        assert_eq!(poll_until_cancelled(Pin::new(&mut future),||cancel.get(),||{},||cancel.set(true)),None);
        drop(future);assert_eq!((polls.get(),drops.get()),(1,1));
    }
    #[test]
    fn completed_durable_result_wins_over_late_cancellation(){
        let polls=Cell::new(0);let drops=Cell::new(0);let cancel=Cell::new(false);
        let mut future=Probe{polls:&polls,drops:&drops,commit_on_poll:Some(2),late_cancel:&cancel};
        assert_eq!(poll_until_cancelled(Pin::new(&mut future),||cancel.get(),||{},||{}),Some(42));
        assert!(cancel.get());drop(future);assert_eq!((polls.get(),drops.get()),(2,1));
    }
}
