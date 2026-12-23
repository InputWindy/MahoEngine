# Maho2 Transaction, copyright (c) 2026 InputWindy. See LICENSE.Maho2.txt.
maho_add_common_interface(Transaction)
target_link_libraries(MahoTransactionInterface INTERFACE Maho::Runtime Maho::Archive Maho::Reflect)
maho_add_plugin(NAME MahoTransaction MODULE Transaction DEFAULT
                SOURCES Private/TransactionModule.cpp PRIVATE_DEPS Maho::Transaction Maho::Log)
