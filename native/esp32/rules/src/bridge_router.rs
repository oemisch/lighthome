//! Route concrete Matter paths by stable endpoint, never by configuration slot.
//! Leaf handlers are passive. The managed Zigbee worker owns background work.
use alloc::vec::Vec;
use rs_matter::{
    dm::{
        AsyncHandler, HandlerContext, InvokeContext, InvokeReply, LifecycleOp, MatchContext,
        ReadContext, ReadReply, WriteContext,
    },
    error::{Error, ErrorCode},
};

pub(crate) struct LeafRouter<H>(pub Vec<(u16, H)>);

impl<H> LeafRouter<H> {
    fn resolve(&self, ctx: &impl MatchContext) -> Result<&H, Error> {
        let id = ctx.endpt().ok_or(ErrorCode::EndpointNotFound)?;
        self.0
            .iter()
            .find(|(e, _)| *e == id)
            .map(|(_, h)| h)
            .ok_or_else(|| ErrorCode::EndpointNotFound.into())
    }
}

impl<H: AsyncHandler> AsyncHandler for LeafRouter<H> {
    async fn read(&self, ctx: impl ReadContext, reply: impl ReadReply) -> Result<(), Error> {
        self.resolve(&ctx)?.read(ctx, reply).await
    }
    async fn invoke(&self, ctx: impl InvokeContext, reply: impl InvokeReply) -> Result<(), Error> {
        self.resolve(&ctx)?.invoke(ctx, reply).await
    }
    async fn write(&self, ctx: impl WriteContext) -> Result<(), Error> {
        self.resolve(&ctx)?.write(ctx).await
    }
    fn bump_dataver(&self, ctx: impl MatchContext) {
        for (endpoint, handler) in &self.0 {
            if ctx.endpt().is_none_or(|id| id == *endpoint) {
                handler.bump_dataver(&ctx);
            }
        }
    }
    fn lifecycle(&self, ctx: impl HandlerContext, op: LifecycleOp) -> Result<(), Error> {
        let mut result = Ok(());
        for (_, handler) in &self.0 {
            result = result.and(handler.lifecycle(&ctx, op));
        }
        result
    }
}
