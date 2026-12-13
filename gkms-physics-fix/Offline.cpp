// Standalone x64 microbenchmark. No game or Unity runtime is loaded.
// Reuse the production dispatch, sampler, solver, and collision code in one
// translation unit so their internal math can run with a synthetic stream.
// Static/camera transforms are fixtures. The game's own Burst call is NOT
// timed: StepPort is only a same-input C++ proxy, and empty() isolates the
// wrapper overhead. Do not interpret these timings as game FPS or Burst costs.
#include "Bindings.hpp"
#include "SwingWind.hpp" // before Windows defines the "small" macro
#include "SwingCollision.cpp"
#include "SwingOutput.cpp"
#include "SwingSolver.cpp"
#include "SwingPhysicsFix.cpp"
#include <cstdlib>
#include <cstdarg>

namespace GakumasLocal::SwingPhysicsFix {
    namespace {
        struct StaticShape { Collider shape; std::uint8_t pad[0x88 - sizeof(Collider)]; };
        struct Rig {
            UnsafeListHead *dyn, *chain, *statics, *breast;
            float time;
            bool seated, common;
            ReadOnlyHandle root, hips;
            ManageData manage;
        };
        struct Fixture {
            std::vector<DynamicBone> bones;
            std::vector<StaticShape> shapes;
            std::vector<Quat> rotations;
            std::vector<AffineTx> roots;
            UnsafeListHead dyn{}, statics{};
            Rig rig{};
            AnimationStream stream{};
            int lanes;
            float dt;
            unsigned originals = 0;
            Fixture(int count, int fps) : bones(count), shapes(12), rotations(count, Identity()),
                    roots(count, AffineTx{{}, Identity()}), lanes(count/8), dt(1.0f/fps) {
                dyn = {reinterpret_cast<std::uint8_t*>(bones.data()), count, count};
                statics = {reinterpret_cast<std::uint8_t*>(shapes.data()), 12, 12};
                rig.dyn = &dyn; rig.statics = &statics; stream.bindingsVersion = 1; stream.input = this;
                auto& m = rig.manage;
                m.weight = m.swingPowerWeight = m.rootWeight = m.rootHorizontalWeight = m.rootVerticalWeight = 1;
                for (int i=0; i<count; ++i) {
                    auto& b = bones[i];
                    int layer = i/lanes, lane = i%lanes;
                    b.active = 1; b.childIndex = layer==7 ? -1 : i+lanes; b.parentIndex = layer ? i-lanes : -1;
                    b.depth = layer; b.referenceLimit.boneIndex = -1;
                    b.boneAxis = {0,-1,0}; b.boneLength = 0.05f;
                    b.localTx = b.modelingLocalTx = {{0,-0.05f,0},Identity()};
                    b.defaultRotation = Identity();
                    b.parentTx = b.selfTx = {{(lane-lanes*.5f)*0.025f,1.5f-layer*.05f,0},Identity()};
                    roots[i] = b.selfTx;
                    b.driven = {1,i,i}; b.spring = .86f; b.damping=.33f; b.stiffness=.08f; b.rootWeight=.5f;
                    b.collider.active=1; b.collider.type=0; b.collider.collisionMask=1; b.collider.floatA=.006f;
                    b.collider.scale=1; b.collider.fastHitRadius=.006f;
                }
                for (int i=0; i<12; ++i) {
                    auto& c=shapes[i].shape;
                    c.active=1; c.type=0; c.collisionMask=1; c.scale=1; c.floatA=.048f;
                    Collision::UpdateCollider(&c, {(i%4-1.5f)*.085f,1.2f+(i/4)*.1f,.048f}, {}, Identity());
                }
            }
            void move(int tick) {
                const float phase=tick*dt*4.0f;
                for (int i=0; i<lanes; ++i) {
                    roots[i].t.x=(i-lanes*.5f)*.025f + .02f*std::sin(phase);
                    roots[i].t.z=.014f*std::cos(phase);
                }
            }
        };
        Fixture& actor(const AnimationStream& stream) { return *static_cast<Fixture*>(stream.input); }
        void Configure() {
            layout.dynamicBones=offsetof(Rig,dyn); layout.staticBones=offsetof(Rig,statics);
            layout.chainBones=offsetof(Rig,chain); layout.breastBones=offsetof(Rig,breast);
            layout.time=offsetof(Rig,time); layout.dynamicBoneSize=sizeof(DynamicBone);
            layout.chainBoneSize=sizeof(ChainBone); layout.breastBoneSize=0x1b8;
            available=true;
            getDeltaTime=[](void* st) { return actor(*static_cast<AnimationStream*>(st)).dt; };
            auto& o=Output::L;
            o.skeletonDynamicBones=layout.dynamicBones; o.skeletonBreastBones=layout.breastBones;
            o.dynamicSize=sizeof(DynamicBone); o.dynActive=offsetof(DynamicBone,active);
            o.dynChildIndex=offsetof(DynamicBone,childIndex); o.dynDynamicType=offsetof(DynamicBone,dynamicType);
            o.dynDriven=offsetof(DynamicBone,driven);
            Output::getLocalRotation=[](void* h,void* s,float* v) {
                std::memcpy(v,&actor(*static_cast<AnimationStream*>(s)).rotations[static_cast<StreamHandle*>(h)->handleIndex],sizeof(Quat));
            };
            Output::setLocalRotation=[](void* h,void* s,float* v) {
                std::memcpy(&actor(*static_cast<AnimationStream*>(s)).rotations[static_cast<StreamHandle*>(h)->handleIndex],v,sizeof(Quat));
            };
            Output::ready=true;
            auto& c=Collision::L;
            c.skeletonDynamicBones=layout.dynamicBones; c.skeletonChainBones=layout.chainBones;
            c.dynamicSize=sizeof(DynamicBone); c.chainSize=sizeof(ChainBone); c.staticSize=sizeof(StaticShape);
            c.dynCollider=offsetof(DynamicBone,collider); c.dynCollision=offsetof(DynamicBone,collision);
            c.dynParentIndex=offsetof(DynamicBone,parentIndex); c.dynChildIndex=offsetof(DynamicBone,childIndex);
            c.dynBoneLength=offsetof(DynamicBone,boneLength); c.dynSelfTx=offsetof(DynamicBone,selfTx);
            c.dynLocalTx=offsetof(DynamicBone,localTx); c.dynParentTx=offsetof(DynamicBone,parentTx);
            c.dynChildSpeed=offsetof(DynamicBone,childSpeed); c.dynRootWeight=offsetof(DynamicBone,rootWeight);
            c.dynDynamicType=offsetof(DynamicBone,dynamicType);
            c.chainCollider=offsetof(ChainBone,collider); c.chainCollision=offsetof(ChainBone,collision);
            c.manageRootWeight=offsetof(ManageData,rootWeight); Collision::initialized=true;
            auto& sl=Solver::L;
            sl.dynamicBones=layout.dynamicBones; sl.staticBones=layout.staticBones; sl.chainBones=layout.chainBones;
            sl.breastBones=layout.breastBones; sl.seatedEnable=offsetof(Rig,seated); sl.isCmmn=offsetof(Rig,common);
            sl.time=layout.time; sl.rootHandle=offsetof(Rig,root); sl.hipsHandle=offsetof(Rig,hips);
            sl.manageProperty=offsetof(Rig,manage); sl.staticSize=c.staticSize; sl.breastSize=0x1b8;
            auto& g=Solver::G;
            g.parentIsValid=[](ReadOnlyHandle*,AnimationStream*,void*) {return false;};
            g.manageGet=[](void* p,AnimationStream,const void*) {return *static_cast<ManageData*>(p);};
            g.getDeltaTime=[](AnimationStream* s){return actor(*s).dt;};
            g.drivenGlobal=[](StreamHandle* h,AnimationStream* s,Float3* p,Quat* q,void*) {
                const auto& tx=actor(*s).roots[h->handleIndex]; *p=tx.t; *q=tx.r;
            };
            g.setRotation=[](StreamHandle* h,AnimationStream s,Quat v,const void*) {actor(s).rotations[h->handleIndex]=v;};
            Solver::SetGameFunctions([](const Solver::FrameInputs&){return true;},[](const Solver::FrameInputs&){return true;},"fixture");
            Solver::initialized=true;
        }
        void empty(void* context) {
            auto& a=*static_cast<Fixture*>(context);
            ++a.originals; a.rig.time+=a.dt;
        }
        void port(void* context) {
            auto& a=*static_cast<Fixture*>(context);
            empty(context);
            Solver::Frame frame{};
            const AffineTx origin{{},Identity()};
            if (!Solver::MakeFrame({&a.rig,&a.stream,&a.rig.manage,&origin,&origin,{},1},frame)) std::abort();
            frame.rootLocal=a.roots.data();
            Collision::Scope scope(&a.rig,nullptr,Collision::Mode::Port,1);
            Solver::StepPort(frame);
        }
        void measure(int size,int fps,int mode) {
            states.clear();
            Fixture a(size,fps);
            Config::enabled = mode >= 2;
            Config::swingSolverMode = mode==4 ? 2 : 0;
            const auto original=mode==2 ? empty : port;
            auto tick=[&](int i) { a.move(i); Enter(&a.rig,&a.stream,original,&a); };
            for(int i=0;i<100;++i) tick(i);
            statCalls=0; statSteps=0; statHolds=0; statInterpolated=0; statResyncs=0;
            Solver::TakeStats(); Collision::TakeStats();
            a.originals=0;
            using Clock=std::chrono::steady_clock;
            constexpr int rounds=3, batch=240;
            std::array<double,rounds> samples{};
            for(int r=0;r<rounds;++r) {
                const auto start=Clock::now();
                for(int i=0;i<batch;++i) tick(100+r*batch+i);
                samples[r]=std::chrono::duration<double,std::micro>(Clock::now()-start).count()/batch;
            }
            std::sort(samples.begin(),samples.end());
            float sum=0;
            for(const auto& q:a.rotations) sum+=std::abs(q.x)+std::abs(q.y)+std::abs(q.z);
            constexpr int ticks=rounds*batch;
            if (!std::isfinite(sum) || (mode!=2 && sum<=0) || Solver::failed ||
                (mode<2 && (statCalls!=0 || a.originals!=ticks)) ||
                (mode==4 && (a.originals!=0 || Solver::statFrames==0)) ||
                ((mode==2 || mode==3) && (std::abs((int)statSteps.load() - ticks*60/fps)>2 ||
                  statResyncs!=0 || statHolds!=statInterpolated.load() || a.originals!=statSteps))) std::abort();
            const char* names[]={"off-port","fps0-port","fix-empty","fix-port","enhanced"};
            std::printf("bones=%d fps=%d mode=%s median_us=%.3f calls=%llu steps=%llu holds=%llu interp=%llu orig=%u checksum=%.4f\n",
               size,fps,names[mode],samples[rounds/2],statCalls.load(),statSteps.load(),statHolds.load(),statInterpolated.load(),a.originals,sum);
            if (mode==4) std::printf("  %s\n  %s\n",Solver::TakeStats().c_str(),Collision::TakeStats().c_str());
            std::fflush(stdout);
        }
    }
    void benchmark() {
        Configure();
        for (int size:{128,384}) for(int fps:{30,60,120,240}) for(int mode:{0,2,3,4}) measure(size,fps,mode);
    }
}
int main() {GakumasLocal::SwingPhysicsFix::benchmark();}
